// GPU timelines, fence completion and sync files.
#include "vm.h"
#include "gpu.h"
#include <sys/socket.h>

#define MAXFENCE 1024

// The renderer can call back even during a renderer call: fences and timelines have their own
// lock, taken last and never held across a call to the renderer.
pthread_mutex_t fence_lock = PTHREAD_MUTEX_INITIALIZER;
pthread_cond_t gpu_cond = PTHREAD_COND_INITIALIZER;
// Under fence_lock. Monotonic ids keep old waiters done even after a node slot is reused.
static uint64_t retired[MAXGPUFD];
static struct fence {
  int used, h, wfd;
  dev_t dev;
  ino_t ino;
  struct syncobj *obj;  // opaque fd instead of a pollable fence
  int dma;  // resource id for a dma-buf. All aliases share the resource's reservation.
  char name[32];
  struct point *points;
  unsigned n, next;  // first unfinished point, n once signalled
} fences[MAXFENCE];
static int dma_count;
// Resolve received readers by dev/ino once at adoption. The pinned host fd
// keeps the resource and its immutable size live without locking on every I/O.
static uint16_t dma_fds[MAXHOSTFD];
static uint64_t fence_next = 1;
// what each timeline has signalled (ring 0 of context 0: the global one)
static struct timeline { uint32_t ctx, ring; uint64_t done; } *tl;
static int ntl, captl;

static int tl_find(uint32_t ctx, uint32_t ring) {
  for (int k = 0; k < ntl; k++) if (tl[k].ctx == ctx && tl[k].ring == ring) return k;
  return -1;
}
static uint64_t tl_done(uint32_t ctx, uint32_t ring) {
  int k = tl_find(ctx, ring);
  return k < 0 ? UINT64_MAX : tl[k].done;  // context gone
}
static _Atomic int dead;
int gpu_dead(void) { return dead; }
int point_done(struct point p) {
  if (dead) return 1;
  return (p.slot >= 0 && retired[p.slot] >= p.id) || tl_done(p.ctx, p.ring) >= p.id;
}
// Keep the writer even after signalling. The kernel counts readers in queued SCM_RIGHTS
// messages too, including when no guest has a descriptor to look up.
int gpu_readers_gone(int wfd) {
  struct pollfd p = {wfd, POLLOUT, 0};
  int n;
  do { n = poll(&p, 1, 0); } while (n < 0 && errno == EINTR);
  return n == 1 && (p.revents & (POLLHUP | POLLERR));
}

static void fence_drop(int f) {
  close(fences[f].wfd);
  syncobj_put(fences[f].obj);
  free(fences[f].points);
  memset(&fences[f], 0, sizeof fences[f]);
}

// Called at creation (including the empty set) and until the first signal.
static void fence_check(struct fence *f) {
  while (f->next < f->n && point_done(f->points[f->next])) f->next++;
  if (f->next < f->n) return;
  char b = 1;
  while (write(f->wfd, &b, 1) < 0 && errno == EINTR) {}
}

// The public pipe tracks SCM_RIGHTS lifetime. Only poll and kqueue see this
// private socket pair, allocated on first watch and closed with the pinned h.
// A byte toward fd[0] signals POLLIN. Filling the reverse direction suppresses
// POLLOUT independently, including when only readers remain. Under fence_lock.
static struct dma_watch {
  struct dma_watch *next;
  struct res *bo;
  int h, fd[2], ready;
} *watches;

static int points_done(const struct point_set *set) {
  for (int i = 0; i < set->n; i++) if (!point_done(set->points[i])) return 0;
  return 1;
}
static void watch_update(struct dma_watch *w) {
  int ready = 0;
  if (points_done(&w->bo->writers)) {
    ready = POLLIN;
    if (points_done(&w->bo->readers)) ready |= POLLOUT;
  }
  int changed = w->ready ^ ready;
  int fd = w->fd[0], peer = w->fd[1];
  char buf[1024];
  if (changed & POLLIN) {
    char b = 1;
    if (ready & POLLIN) {
      while (write(peer, &b, 1) < 0 && errno == EINTR) {}
    } else {
      while (read(fd, &b, 1) < 0 && errno == EINTR) {}
    }
  }
  if (changed & POLLOUT) {
    if (ready & POLLOUT) {
      while (read(peer, buf, sizeof buf) > 0 || errno == EINTR) {}
    } else {
      memset(buf, 0, sizeof buf);
      while (write(fd, buf, sizeof buf) > 0 || errno == EINTR) {}
    }
  }
  w->ready = ready;
}
void dma_poll_update(struct res *r) {
  for (struct dma_watch *w = watches; w; w = w->next)
    if (!r || w->bo == r) watch_update(w);
}

int gpu_dma_poll_fd(int h) {
  int r = dma_resource(h);
  if (!r) return h;
  pthread_mutex_lock(&fence_lock);
  struct dma_watch *w = watches;
  while (w && w->h != h) w = w->next;
  if (!w) {
    w = calloc(1, sizeof *w);
    int size = 1024;
    if (!w || socketpair(AF_UNIX, SOCK_STREAM, 0, w->fd)) goto fail;
    if (setsockopt(w->fd[0], SOL_SOCKET, SO_SNDBUF, &size, sizeof size) ||
        fcntl(w->fd[0], F_SETFL, O_NONBLOCK) || fcntl(w->fd[1], F_SETFL, O_NONBLOCK)) {
      close(w->fd[0]); close(w->fd[1]);
      goto fail;
    }
    fcntl(w->fd[0], F_SETFD, FD_CLOEXEC);
    fcntl(w->fd[1], F_SETFD, FD_CLOEXEC);
    w->h = h;
    w->bo = &gpu.res[r];
    w->ready = POLLOUT;
    watch_update(w);
    w->next = watches;
    watches = w;
  }
  int fd = w->fd[0];
  pthread_mutex_unlock(&fence_lock);
  return fd;
fail:
  free(w);
  pthread_mutex_unlock(&fence_lock);
  return -1;
}
static void watch_close(int h) {
  struct dma_watch **at = &watches;
  while (*at && (*at)->h != h) at = &(*at)->next;
  if (!*at) return;
  struct dma_watch *w = *at;
  *at = w->next;
  close(w->fd[0]); close(w->fd[1]);
  free(w);
}

static void fence_signal(uint32_t ctx, uint32_t ring, int retiring) {
  for (int i = 0; i < MAXFENCE; i++) {
    struct fence *f = &fences[i];
    if (!f->used || f->next == f->n) continue;
    struct point p = f->points[f->next];
    if (!retiring && (p.ctx != ctx || p.ring != ring)) continue;
    if (f->h < 0 && gpu_readers_gone(f->wfd)) { fence_drop(i); continue; }
    fence_check(f);
  }
  dma_poll_update(NULL);
  pthread_cond_broadcast(&gpu_cond);
}
// Keep reservations intact: a submission in flight can still roll one back.
void gpu_device_lost(void) {
  pthread_mutex_lock(&fence_lock);
  dead = 1;
  fence_signal(0, 0, 1);
  pthread_mutex_unlock(&fence_lock);
}
#define TRACE_FENCES 1024
static uint64_t fence_t0[TRACE_FENCES];
void gpu_fence_done(uint32_t ctx, uint32_t ring, int ringed, uint64_t id) {
  pthread_mutex_lock(&fence_lock);
  if (gpu.trace) fprintf(stderr, "[dockless gpu] fence %llu ctx %u ring %u flags %u: %.2f ms\n",
                     (unsigned long long)id, ctx, ring, ringed ? 3u : 1u, (mono_ns() - fence_t0[id % TRACE_FENCES]) / 1e6);
  if (!ringed) ctx = ring = 0;
  int k = tl_find(ctx, ring);
  if (k >= 0 && id > tl[k].done) {
    tl[k].done = id;
    fence_signal(ctx, ring, 0);
  }
  pthread_mutex_unlock(&fence_lock);
}
void gpu_wake(void) {
  if (gpu_state_load() <= 0) return;
  pthread_mutex_lock(&fence_lock);
  pthread_cond_broadcast(&gpu_cond);
  pthread_mutex_unlock(&fence_lock);
}
// Wait on a timeline point, not a slot that close may reuse while we sleep.
int fence_wait(vtask_t *t, struct point p) {
  pthread_mutex_lock(&fence_lock);
  int busy = !point_done(p);
  pthread_mutex_unlock(&fence_lock);
  if (!busy) return 0;
  park(t);
  pthread_mutex_lock(&fence_lock);
  while (!point_done(p) && !t->dead && !deliverable(t)) pthread_cond_wait(&gpu_cond, &fence_lock);
  int e = !point_done(p) ? -EINTR : 0;
  pthread_mutex_unlock(&fence_lock);
  unpark(t);
  return e;
}

static int fence_by_stat(const struct stat *st) {
  for (int k = 0; k < MAXFENCE; k++)
    if (fences[k].used && fences[k].dev == st->st_dev && fences[k].ino == st->st_ino) return k;
  return -1;
}

const char *gpu_anon_inode(struct stat *st) {
  if (!S_ISFIFO(st->st_mode) || gpu_state_load() <= 0) return 0;
  pthread_mutex_lock(&fence_lock);
  int k = fence_by_stat(st);
  const char *name = NULL;
  if (k >= 0) {
    struct fence *f = &fences[k];
    name = f->dma ? "/dmabuf:" : f->obj ? "anon_inode:syncobj" : "anon_inode:sync_file";
    st->st_mode = 0600;
    st->st_size = f->dma ? gpu.res[f->dma].size : 0;
    if (f->dma) st->st_ino = gpu.res[f->dma].serial;
  }
  pthread_mutex_unlock(&fence_lock);
  return name;
}

// Cache one pinned or adopted host number. href_put invalidates it before reuse.
static int fence_by_fd(int h) {
  for (int k = 0; k < MAXFENCE; k++) if (fences[k].used && fences[k].h == h) return k;
  return -1;
}

static int fence_of(int h) {
  if (h < 0) return -1;
  int k = fence_by_fd(h);
  struct stat st;
  if (k >= 0 || fstat(h, &st) || !S_ISFIFO(st.st_mode)) return k;
  k = fence_by_stat(&st);
  if (k >= 0 && fences[k].h < 0) fences[k].h = h;
  return k;
}

void sync_file_close(int h) {
  if ((unsigned)h < MAXHOSTFD) __atomic_store_n(&dma_fds[h], 0, __ATOMIC_RELEASE);
  pthread_mutex_lock(&fence_lock);
  watch_close(h);
  int f = fence_by_fd(h);
  if (f >= 0) fences[f].h = -1;
  pthread_mutex_unlock(&fence_lock);
}

// Reclaim before asking for another pipe, even if the last reader went away
// without a guest close (e.g. a discarded message).
int sync_file_reap(void) {
  int live = 0;
  pthread_mutex_lock(&fence_lock);
  for (int k = 0; k < MAXFENCE; k++) {
    if (!fences[k].used || fences[k].dma) continue;
    if (fences[k].h < 0 && gpu_readers_gone(fences[k].wfd)) fence_drop(k);
    else live++;
  }
  pthread_mutex_unlock(&fence_lock);
  return live;
}

int sync_file_slot(int h) {
  pthread_mutex_lock(&fence_lock);
  int slot = fence_of(h);
  if (slot >= 0 && (fences[slot].obj || fences[slot].dma)) slot = -1;
  pthread_mutex_unlock(&fence_lock);
  return slot;
}

static int pipe_create(proc_t *p, struct syncobj *obj, const struct point *points, unsigned n,
                       const char *name, int cloexec, int dma) {
  sync_file_reap();
  int pp[2];
  struct stat st;
  int e = sys_pipe_obj(pp, cloexec ? 02000000 : 0, &st);
  if (e) return e;
  struct point *copy = n ? malloc(n * sizeof *copy) : NULL;
  if (copy) memcpy(copy, points, n * sizeof *copy);
  pthread_mutex_lock(&fence_lock);
  int k;
  for (k = 0; k < MAXFENCE && fences[k].used; k++) {}
  // fd_adopt would call gpu_closed on failure while EXECBUFFER holds gpu_lock.
  int fd = -ENOMEM;
  if (k < MAXFENCE && (!n || copy))
    fd = pp[0] >= MAXHOSTFD ? -24 : fd_install(p, pp[0], 0, cloexec);
  if (fd >= 0) {
    struct fence *f = &fences[k];
    *f = (struct fence){.used = 1, .h = pp[0], .wfd = pp[1], .dev = st.st_dev, .ino = st.st_ino,
                        .obj = obj, .points = copy, .n = n};
    strlcpy(f->name, name && *name ? name : "virtio_gpu", sizeof f->name);
    if (dma) {
      f->dma = dma;
      gpu.res[dma].dma.files++;
      __atomic_store_n(&dma_fds[pp[0]], dma, __ATOMIC_RELEASE);
      __atomic_add_fetch(&dma_count, 1, __ATOMIC_RELAXED);
    } else if (obj) syncobj_get(obj);
    else fence_check(f);
  }
  pthread_mutex_unlock(&fence_lock);
  if (fd < 0) { free(copy); close(pp[0]); close(pp[1]); }
  return fd;
}

// proc_lock and gpu_lock held. Reuse the reader when possible. If the only
// reader is in transit, another pipe can represent the same dma-buf inode.
int dma_export(proc_t *p, int r, unsigned flags) {
  int cloexec = !!(flags & 02000000);
  if (gpu.res[r].dma.files) {
    pthread_mutex_lock(&fence_lock);
    int h = -1;
    for (int i = 0; i < MAXFENCE; i++) if (fences[i].dma == r && fences[i].h >= 0) {
      h = fences[i].h;
      break;
    }
    pthread_mutex_unlock(&fence_lock);
    if (h >= 0) return fd_install(p, h, 0, cloexec);
  }
  if (!gpu.res[r].dma.access) gpu.res[r].dma.access = (flags & 2) + 1;
  int fd = pipe_create(p, NULL, NULL, 0, NULL, cloexec, r);
  if (fd < 0 && !gpu.res[r].dma.files) gpu.res[r].dma.access = 0;
  return fd;
}

void gpu_dma_adopt(int h) {
  if ((unsigned)h >= MAXHOSTFD || !__atomic_load_n(&dma_count, __ATOMIC_RELAXED)) return;
  struct stat st;
  if (fstat(h, &st) || !S_ISFIFO(st.st_mode)) return;
  pthread_mutex_lock(&fence_lock);
  int k = fence_by_stat(&st);
  if (k >= 0 && fences[k].dma) {
    if (fences[k].h < 0) fences[k].h = h;
    __atomic_store_n(&dma_fds[h], fences[k].dma, __ATOMIC_RELEASE);
  }
  pthread_mutex_unlock(&fence_lock);
}

int dma_resource(int h) {
  return (unsigned)h < MAXHOSTFD ? __atomic_load_n(&dma_fds[h], __ATOMIC_ACQUIRE) : 0;
}

// Sync files and syncobj fds have no read or write (Linux: EINVAL). Their pipe byte is the readiness.
int gpu_sync_fd(int h) {
  if (gpu_state_load() <= 0) return 0;
  pthread_mutex_lock(&fence_lock);
  int k = fence_of(h);
  int sync = k >= 0 && !fences[k].dma;
  pthread_mutex_unlock(&fence_lock);
  return sync;
}

int64_t gpu_dma_size(int h) {
  int r = dma_resource(h);
  return r ? (int64_t)gpu.res[r].size : -1;
}

// A renderer unref can call back. Release fence_lock before dropping the resource.
void dma_reap(void) {
  if (!__atomic_load_n(&dma_count, __ATOMIC_RELAXED)) return;
  pthread_mutex_lock(&fence_lock);
  for (int i = 0; i < MAXFENCE; i++) {
    struct fence *f = &fences[i];
    if (!f->dma || f->h >= 0 || !gpu_readers_gone(f->wfd)) continue;
    int r = f->dma;
    fence_drop(i);
    __atomic_sub_fetch(&dma_count, 1, __ATOMIC_RELAXED);
    pthread_mutex_unlock(&fence_lock);
    gpu.res[r].dma.files--;
    res_drop(r);
    pthread_mutex_lock(&fence_lock);
  }
  pthread_mutex_unlock(&fence_lock);
}

void gpu_after_close(void) {
  gpu_nodes_after_close();
  if (!__atomic_load_n(&dma_count, __ATOMIC_RELAXED)) return;
  pthread_mutex_lock(&gpu_lock);
  dma_reap();
  pthread_mutex_unlock(&gpu_lock);
}

int syncobj_fd_create(proc_t *p, struct syncobj *obj) {
  return pipe_create(p, obj, NULL, 0, NULL, 1, 0);
}

// proc_lock pins h, fence_lock protects the registry.
struct syncobj *syncobj_from_fd(int h) {
  int k = h < 0 ? -1 : fence_of(h);
  return k < 0 ? NULL : fences[k].obj;
}

int point_union(struct point *unique, unsigned n, const struct point *points, size_t count) {
  for (size_t i = 0; i < count; i++) {
    struct point pt = points[i];
    unsigned j = 0;
    // Points retired by different submitter slots stay apart (see exec_submit).
    while (j < n && (unique[j].ctx != pt.ctx || unique[j].ring != pt.ring || unique[j].slot != pt.slot)) j++;
    if (j == n) {
      if (n == MAX_SYNC_POINTS) return -ENOMEM;
      unique[n++] = pt;
    } else if (pt.id > unique[j].id) unique[j] = pt;
  }

  return (int)n;
}

int sync_file_create(proc_t *p, const struct point *points, size_t count, const char *name, int cloexec) {
  struct point unique[MAX_SYNC_POINTS];
  int n = point_union(unique, 0, points, count);
  if (n < 0) return n;
  return pipe_create(p, NULL, unique, n, name, cloexec, 0);
}

int sync_file_points(int h, struct point *out) {
  pthread_mutex_lock(&fence_lock);
  int k = h < 0 ? -1 : fence_of(h);
  int n = k < 0 || fences[k].obj || fences[k].dma ? -ENOENT : (int)fences[k].n;
  if (n > 0) memcpy(out, fences[k].points, n * sizeof *out);
  pthread_mutex_unlock(&fence_lock);
  return n;
}

// Snapshot before sleeping so close and slot reuse cannot change the wait.
int sync_file_wait(vtask_t *t, int fd) {
  struct point points[MAX_SYNC_POINTS];
  pthread_mutex_lock(&proc_lock);
  int n = sync_file_points(fd_host(t->proc, fd), points);
  pthread_mutex_unlock(&proc_lock);
  if (n < 0) return -EINVAL;
  for (int i = 0; i < n; i++) {
    int e = fence_wait(t, points[i]);
    if (e) return e;
  }
  return 0;
}

int sync_file_info(struct gpu_request *q) {
  struct { char name[32]; int32_t status; uint32_t flags, num_fences, pad; uint64_t info; } *fi = (void *)q->a;
  struct { char obj[32], drv[32]; int32_t status; uint32_t flags; uint64_t ts; } in[MAX_SYNC_POINTS];
  if (fi->flags || fi->pad) return -EINVAL;
  pthread_mutex_lock(&fence_lock);
  struct fence *f = &fences[q->slot];
  unsigned n = f->n;
  if (fi->num_fences && fi->num_fences < n) {
    pthread_mutex_unlock(&fence_lock);
    return -EINVAL;
  }
  memcpy(fi->name, f->name, sizeof fi->name);
  fi->status = f->next == n;
  if (fi->num_fences) for (unsigned i = 0; i < n; i++) {
    struct point pt = f->points[i];
    memset(&in[i], 0, sizeof in[i]);
    snprintf(in[i].obj, sizeof in[i].obj, "ctx %u ring %u", pt.ctx, pt.ring);
    strlcpy(in[i].drv, "virtio_gpu", sizeof in[i].drv);
    in[i].status = point_done(pt);
  }
  pthread_mutex_unlock(&fence_lock);
  if (fi->num_fences && n) {
    pthread_mutex_unlock(&gpu_lock);
    int e = user_write(q->m, fi->info, in, n * sizeof *in);
    pthread_mutex_lock(&gpu_lock);
    if (e) return -EFAULT;
  }
  fi->num_fences = n;
  return 0;
}

void fence_retire(int k, uint32_t ctx) {
  pthread_mutex_lock(&fence_lock);
  retired[k] = fence_next - 1;
  for (int i = ntl - 1; i >= 0; i--) if (tl[i].ctx == ctx) tl[i] = tl[--ntl];
  fence_signal(0, 0, 1);  // both ring points and unfenced global work can now be done
  pthread_mutex_unlock(&fence_lock);
}

void fence_set_slot(int h, int slot) {
  pthread_mutex_lock(&fence_lock);
  fences[fence_of(h)].points[0].slot = slot;
  pthread_mutex_unlock(&fence_lock);
}

void fence_cancel(void) {  // gpu_lock kept our reservation last
  pthread_mutex_lock(&fence_lock);
  ntl--;
  pthread_mutex_unlock(&fence_lock);
}

// Reserve the timeline before submitting (fence_lock held).
int fence_reserve(struct point *p, int *added) {
  uint32_t fc = p->ctx, fr = p->ring;
  if (tl_find(fc, fr) < 0) {  // before the renderer can call back
    if (ntl == captl) {
      int n = captl ? 2 * captl : 256;
      struct timeline *more = realloc(tl, n * sizeof *tl);
      if (!more) return -ENOMEM;
      tl = more; captl = n;
    }
    *added = 1;
    tl[ntl++] = (struct timeline){fc, fr, 0};
  }
  p->id = fence_next++;
  if (gpu.trace) fence_t0[p->id % TRACE_FENCES] = mono_ns();
  return 0;
}

void gpu_fence_reset(void) {
  dead = 0;
  while (watches) watch_close(watches->h);
  for (int i = 0; i < MAXFENCE; i++) if (fences[i].used) fence_drop(i);
  free(tl); tl = NULL; ntl = captl = 0;
  memset(retired, 0, sizeof retired);
  if (gpu.trace) memset(fence_t0, 0, sizeof fence_t0);
  memset(dma_fds, 0, sizeof dma_fds);
  dma_count = 0;
  fence_next = 1;
}
