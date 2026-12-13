// GPU timelines, fence completion and sync files.
#include "vm.h"
#include "gpu.h"

#define MAXFENCE 1024

// The renderer can call back even during a renderer call: fences and timelines have their own
// lock, taken last and never held across a call to the renderer.
pthread_mutex_t fence_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t gpu_cond = PTHREAD_COND_INITIALIZER;
// Under fence_lock. Monotonic ids keep old waiters done even after a node slot is reused.
static uint64_t retired[MAXGPUFD];
// a fence: its timeline, and the sync file the guest waits on (a pipe: readable once it signals)
static struct fence { int used; struct point point; int h, wfd; } fences[MAXFENCE];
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
int point_done(struct point p) {
  return (p.slot >= 0 && retired[p.slot] >= p.id) || tl_done(p.ctx, p.ring) >= p.id;
}
static void fence_signal(uint32_t ctx, uint32_t ring, uint64_t id, int slot) {
  for (int i = 0; i < MAXFENCE; i++) {
    struct point p = fences[i].point;
    if (fences[i].used && fences[i].wfd >= 0 &&
        (slot >= 0 ? p.slot == slot : (p.ctx == ctx && p.ring == ring && p.id <= id))) {
      char b = 1;
      if (write(fences[i].wfd, &b, 1) < 0) {}
      close(fences[i].wfd); fences[i].wfd = -1;
    }
  }
  pthread_cond_broadcast(&gpu_cond);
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
    fence_signal(ctx, ring, id, -1);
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

static int fence_of(int h) {
  for (int k = 0; k < MAXFENCE; k++) if (fences[k].used && fences[k].h == h) return k;
  return -1;
}

static void fence_drop(int f) {
  if (fences[f].wfd >= 0) close(fences[f].wfd);
  memset(&fences[f], 0, sizeof fences[f]);
}

void sync_file_close(int h) {
  pthread_mutex_lock(&fence_lock);
  int f = fence_of(h);
  if (f >= 0) fence_drop(f);
  pthread_mutex_unlock(&fence_lock);
}

int sync_file_slot(int h) {
  pthread_mutex_lock(&fence_lock);
  int slot = fence_of(h);
  pthread_mutex_unlock(&fence_lock);
  return slot;
}

// FENCE_FD_IN: the renderer is in order on a ring; a sync file of ours waited for here
int sync_file_wait(vtask_t *t, int fd) {
  pthread_mutex_lock(&proc_lock);
  int h = fd_host(t->proc, fd);
  pthread_mutex_lock(&fence_lock);
  int i = h >= 0 ? fence_of(h) : -1;
  struct point p = i >= 0 ? fences[i].point : (struct point){0};
  pthread_mutex_unlock(&fence_lock);
  pthread_mutex_unlock(&proc_lock);
  return i < 0 ? -EINVAL : fence_wait(t, p);
}

// SYNC_IOC_FILE_INFO: one fence, its status
int sync_file_info(struct gpu_request *q) {
  pthread_mutex_lock(&fence_lock);
  int done = point_done(fences[q->slot].point);
  pthread_mutex_unlock(&fence_lock);
  struct { char name[32]; int32_t status; uint32_t flags, num_fences, pad; uint64_t info; } *fi = (void *)q->a;
  strlcpy(fi->name, "virtio_gpu", sizeof fi->name);
  fi->status = done;
  if (fi->num_fences && fi->info) {
    struct { char obj[32], drv[32]; int32_t status; uint32_t flags; uint64_t ts; } in = {"", "virtio_gpu", done, 0, 0};
    pthread_mutex_unlock(&gpu_lock);  // guest copy
    int e = user_write(q->m, fi->info, &in, sizeof in);
    pthread_mutex_lock(&gpu_lock);
    if (e) return -EFAULT;
  }
  fi->num_fences = 1;
  return 0;
}

void fence_retire(int k, uint32_t ctx) {
  pthread_mutex_lock(&fence_lock);
  retired[k] = fence_next - 1;
  fence_signal(0, 0, 0, k);
  for (int i = ntl - 1; i >= 0; i--) if (tl[i].ctx == ctx) {
    fence_signal(ctx, tl[i].ring, UINT64_MAX, -1);
    tl[i] = tl[--ntl];
  }
  pthread_mutex_unlock(&fence_lock);
}

void fence_set_slot(int h, int slot) {
  pthread_mutex_lock(&fence_lock);
  fences[fence_of(h)].point.slot = slot;
  pthread_mutex_unlock(&fence_lock);
}

void fence_cancel(void) {  // gpu_lock kept our reservation last
  pthread_mutex_lock(&fence_lock);
  ntl--;
  pthread_mutex_unlock(&fence_lock);
}

// Reserve the timeline and sync file before submitting (fence_lock held).
int fence_reserve(struct point *p, int sync, int wfd, int *added) {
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
  if (sync >= 0) {
    int k;
    for (k = 0; k < MAXFENCE && fences[k].used; k++) {}
    if (k == MAXFENCE) return -ENOMEM;
    fences[k] = (struct fence){1, *p, sync, wfd};
  }
  return 0;
}

void gpu_fence_reset(void) {
  for (int i = 0; i < MAXFENCE; i++) if (fences[i].used) fence_drop(i);
  free(tl); tl = NULL; ntl = captl = 0;
  memset(retired, 0, sizeof retired);
  if (gpu.trace) memset(fence_t0, 0, sizeof fence_t0);
  fence_next = 1;
}
