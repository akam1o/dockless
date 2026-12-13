// DRM syncobjs. fence_lock protects handles, objects, snapshots and pending
// submissions alike, so renderer completion and attachment use one wait queue.
#include "vm.h"
#include "gpu.h"
#include <dockless_testing.h>

#define MAXOBJ 4096
enum { WAIT_ALL = 1, WAIT_SUBMIT = 2, WAIT_AVAILABLE = 4, WAIT_DEADLINE = 8 };
enum { LINUX_ETIME = 62 };

// Every entry depends on all its predecessors. A retained entry is a snapshot,
// independent of later RESET, SIGNAL, destruction or reuse of the handle.
struct payload {
  unsigned refs, n;
  uint64_t value, completed;
  struct payload *prev;
  struct point points[];
};
struct dependency {
  struct syncobj *obj;
  struct payload *f;
  uint64_t value;
  struct dependency *next;
  int reset;
};
static struct syncobj {
  unsigned refs;
  struct payload *head;  // NULL: no fence. An empty payload is signalled.
  struct dependency *waiting;
} objects[MAXOBJ];
static struct syncobj **handles[MAXGPUFD];

static struct payload *payload_new(uint64_t value, unsigned n) {
  struct payload *f = calloc(1, sizeof *f + n * sizeof(struct point));
  if (f) { f->refs = 1; f->value = value; f->n = n; }
  return f;
}
static void payload_put(struct payload *f) {
  while (f && !--f->refs) {
    struct payload *prev = f->prev;
    free(f);
    f = prev;
  }
}

void syncobj_get(struct syncobj *obj) { obj->refs++; }
void syncobj_put(struct syncobj *obj) {
  if (obj && !--obj->refs) {
    payload_put(obj->head);
    obj->head = NULL;
  }
}
void syncobj_close(int slot) {
  pthread_mutex_lock(&fence_lock);
  if (handles[slot]) {
    for (int i = 1; i <= MAXOBJ; i++) syncobj_put(handles[slot][i]);
    free(handles[slot]);
    handles[slot] = NULL;
  }
  pthread_mutex_unlock(&fence_lock);
}

int dkl_test_gpu_syncobjs(void) {
  sync_file_reap();
  int n = 0;
  pthread_mutex_lock(&fence_lock);
  for (int i = 0; i < MAXOBJ; i++) n += !!objects[i].refs;
  pthread_mutex_unlock(&fence_lock);
  return n;
}

static struct syncobj *lookup(int slot, uint32_t h) {
  return handles[slot] && h <= MAXOBJ ? handles[slot][h] : NULL;
}
static int install(int slot, struct syncobj *obj, uint32_t *handle) {
  if (!handles[slot]) handles[slot] = calloc(MAXOBJ + 1, sizeof *handles[slot]);
  if (!handles[slot]) return -ENOMEM;
  for (unsigned h = 1; h <= MAXOBJ; h++) if (!handles[slot][h]) {
    syncobj_get(obj);
    handles[slot][h] = obj;
    *handle = h;
    return 0;
  }
  return -ENOMEM;
}

static int create(int slot, unsigned flags, uint32_t *h) {
  if (flags > 1) return -EINVAL;
  for (int i = 0; i < MAXOBJ; i++) if (!objects[i].refs) {
    struct payload *f = flags ? payload_new(0, 0) : NULL;
    if (flags && !f) return -ENOMEM;
    int e = install(slot, &objects[i], h);
    if (e) payload_put(f);
    else objects[i].head = f;
    return e;
  }
  return -ENOMEM;
}

static int done(struct payload *f) {
  for (; f; f = f->prev)
    for (unsigned i = 0; i < f->n; i++) if (!point_done(f->points[i])) return 0;
  return 1;
}

// Point zero always selects the current fence. A gap is covered by the
// earliest submitted value >= the request. Completed prefixes can be dropped.
static struct payload signalled = {.refs = 1};
static struct payload *find(struct syncobj *obj, uint64_t value) {
  struct payload *f = obj->head;
  if (!value) return f;
  if (!f || value > f->value) return NULL;
  while (f->prev && f->prev->value >= value) f = f->prev;
  return f->completed >= value ? &signalled : f;
}

// Discard the completed prefix even when a stream of submissions keeps
// the head busy. Snapshots hold their own references to older entries.
static uint64_t query(struct payload *head, int submitted) {
  if (!head || submitted) return head ? head->value : 0;
  struct payload *pending = NULL;
  for (struct payload *f = head; f; f = f->prev) {
    for (unsigned i = 0; i < f->n; i++) if (!point_done(f->points[i])) {
      pending = f;
      break;
    }
  }
  struct payload *keep = pending ? pending : head;
  if (keep->prev) {
    keep->completed = keep->prev->value;
    payload_put(keep->prev);
    keep->prev = NULL;
  }
  return pending ? pending->completed : head->value;
}

// Consume f. Latch the first matching submission even if another thread
// replaces it before the waiter has resumed.
static void attach(struct syncobj *obj, struct payload *f, int timeline) {
  struct payload *old = obj->head;
  if (timeline && old && f->value < old->value) f->value = old->value;
  if (timeline && old && !done(old)) {
    if (old->prev) query(old, 0);  // prune completed predecessors
    f->prev = old;
  } else {
    if (timeline && old) f->completed = old->value;
    payload_put(old);
  }
  obj->head = f;
  if (!f) return;
  for (struct dependency *d = obj->waiting; d; d = d->next) {
    if (!d->f && (d->f = find(obj, d->value))) d->f->refs++;
  }
  pthread_cond_broadcast(&gpu_cond);
}

static void release(struct dependency *d, unsigned n) {
  for (unsigned i = 0; i < n; i++) {
    payload_put(d[i].f);
    syncobj_put(d[i].obj);
  }
}

static int wait_deps(vtask_t *t, struct dependency *d, unsigned n, unsigned flags,
                     int64_t deadline, uint32_t *first) {
  for (unsigned i = 0; i < n; i++) {
    d[i].f = find(d[i].obj, d[i].value);
    if (d[i].f) d[i].f->refs++;
    else if (!(flags & (WAIT_SUBMIT | WAIT_AVAILABLE))) return -EINVAL;
  }
  int parked = 0, e = 0;
  for (;;) {
    if (gpu_dead()) { e = -EIO; break; }  // includes WAIT_FOR_SUBMIT without a fence
    unsigned ready = 0;
    for (unsigned i = 0; i < n; i++) {
      if (d[i].f && ((flags & WAIT_AVAILABLE) || done(d[i].f))) {
        if (!ready && first) *first = i;
        ready++;
      }
    }
    if (ready == n || (ready && !(flags & WAIT_ALL))) break;
    int64_t now = mono_ns();
    if (deadline <= now) { e = -LINUX_ETIME; break; }
    if (t->dead || deliverable(t)) { e = -EINTR; break; }
    if (!parked) {
      for (unsigned i = 0; i < n; i++) if (!d[i].f) {
        d[i].next = d[i].obj->waiting;
        d[i].obj->waiting = &d[i];
      }
      pthread_mutex_unlock(&fence_lock);
      park(t);
      pthread_mutex_lock(&fence_lock);
      parked = 1;
      continue;
    }
    // Darwin's relative wait avoids converting a guest monotonic deadline
    // to wall time. Recompute after every wake, including spurious wakes.
    if (deadline == INT64_MAX) {
      pthread_cond_wait(&gpu_cond, &fence_lock);
      continue;
    }
    int64_t left = deadline - now;
    struct timespec ts = {left / 1000000000, left % 1000000000};
    pthread_cond_timedwait_relative_np(&gpu_cond, &fence_lock, &ts);
  }
  if (parked) {
    for (unsigned i = n; i--;) {
      struct dependency **p = &d[i].obj->waiting;
      while (*p && *p != &d[i]) p = &(*p)->next;
      if (*p) *p = d[i].next;
    }
    pthread_mutex_unlock(&fence_lock);
    unpark(t);
    pthread_mutex_lock(&fence_lock);
  }
  return e;
}

// Flatten only at the binary boundary, never let a transfer retain a live object.
static struct payload *flatten(struct payload *src, uint64_t value) {
  struct point points[MAX_SYNC_POINTS];
  int n = 0;
  for (; src; src = src->prev) {
    n = point_union(points, n, src->points, src->n);
    if (n < 0) return NULL;
  }
  struct payload *copy = payload_new(value, n);
  if (copy) memcpy(copy->points, points, n * sizeof *points);
  return copy;
}

static int transfer(struct gpu_request *q) {
  struct { uint32_t src, dst; uint64_t from, to; uint32_t flags, pad; } *a = (void *)q->a;
  if (a->pad) return -EINVAL;
  struct dependency d = {.obj = lookup(q->slot, a->src), .value = a->from};
  struct syncobj *dst = lookup(q->slot, a->dst);
  if (!dst || !d.obj) return -ENOENT;
  syncobj_get(dst);
  syncobj_get(d.obj);
  int e = wait_deps(q->t, &d, 1, WAIT_AVAILABLE, (a->flags & WAIT_SUBMIT) ? mono_ns() + 5000000000ull : 0, NULL);
  if (e == -LINUX_ETIME && !(a->flags & WAIT_SUBMIT)) e = -EINVAL;
  if (!e) {
    struct payload *copy = flatten(d.f, a->to);
    if (!copy) e = -ENOMEM;
    else attach(dst, copy, !!a->to);
  }
  release(&d, 1);
  syncobj_put(dst);
  return e;
}

// proc_lock keeps the source fd pinned or the exported fd private through copyout.
static int descriptor(struct gpu_request *q) {
  struct { uint32_t handle, flags; int32_t fd; uint32_t pad; } *a = (void *)q->a;
  if (a->flags > 1 || a->pad) return -EINVAL;
  int e = 0;
  pthread_mutex_lock(&proc_lock);
  int h = q->nr == SO_FD_TO_HANDLE ? fd_host(q->p, a->fd) : -1;
  struct point points[MAX_SYNC_POINTS];
  int n = h >= 0 && a->flags ? sync_file_points(h, points) : -1;
  pthread_mutex_lock(&fence_lock);
  struct syncobj *obj = lookup(q->slot, a->handle);
  if (q->nr == SO_FD_TO_HANDLE) {
    if (!a->flags) {
      obj = syncobj_from_fd(h);
      e = obj ? install(q->slot, obj, &a->handle) : -EINVAL;
    } else if (n < 0) e = -EINVAL;
    else if (!obj) e = -ENOENT;
    else {
      struct payload *f = payload_new(0, n);
      if (!f) e = -ENOMEM;
      else {
        memcpy(f->points, points, n * sizeof *points);
        attach(obj, f, 0);
      }
    }
  } else if (!obj) e = a->flags ? -ENOENT : -EINVAL;
  else if (a->flags && !obj->head) e = -EINVAL;
  else {
    syncobj_get(obj);
    struct payload *f = a->flags ? flatten(obj->head, 0) : NULL;
    pthread_mutex_unlock(&fence_lock);
    int fd = !a->flags ? syncobj_fd_create(q->p, obj) :
             f ? sync_file_create(q->p, f->points, f->n, NULL, 1) : -ENOMEM;
    e = fd < 0 ? fd : sync_copy_out(q, fd, &a->fd, 0);
    pthread_mutex_lock(&fence_lock);
    payload_put(f);
    syncobj_put(obj);
  }
  pthread_mutex_unlock(&fence_lock);
  pthread_mutex_unlock(&proc_lock);
  return e;
}

static int array_ioctl(struct gpu_request *q) {
  struct { uint64_t handles, points; uint32_t n, flags; } *a = (void *)q->a;
  struct { int64_t timeout; uint32_t n, flags, first, pad; uint64_t deadline; } *w = NULL;
  struct { uint64_t handles; uint32_t n, pad; } *binary = (void *)q->a;
  int timeline = q->nr == SO_TIMELINE_WAIT || q->nr == SO_QUERY || q->nr == SO_TIMELINE_SIGNAL;
  int query_points = q->nr == SO_QUERY;
  unsigned allowed = query_points ? 1 : 0;
  if (q->nr == SO_WAIT || q->nr == SO_TIMELINE_WAIT) {
    w = (void *)(q->a + (timeline ? 16 : 8));
    allowed = WAIT_ALL | WAIT_SUBMIT | WAIT_DEADLINE | (timeline ? WAIT_AVAILABLE : 0);
  }
  unsigned n = w ? w->n : timeline ? a->n : binary->n;
  unsigned flags = w ? w->flags : timeline ? a->flags : binary->pad;
  if (flags & ~allowed || n > MAX_SYNCOBJ_ARRAY) return -EINVAL;
  if (!n) return w ? 0 : -EINVAL;

  struct dependency *d = calloc(n, sizeof *d);
  uint32_t handles_in[MAX_SYNCOBJ_ARRAY];
  uint64_t values[MAX_SYNCOBJ_ARRAY] = {0};
  if (!d) return -ENOMEM;
  if (user_read(q->m, a->handles, handles_in, n * sizeof *handles_in) ||
      (timeline && !query_points && a->points && user_read(q->m, a->points, values, n * sizeof *values))) {
    free(d);
    return -EFAULT;
  }
  int e = 0;
  pthread_mutex_lock(&fence_lock);
  for (unsigned i = 0; i < n; i++) {
    d[i].obj = lookup(q->slot, handles_in[i]);
    if (!d[i].obj) { e = -ENOENT; break; }
    syncobj_get(d[i].obj);
    d[i].value = values[i];
    if (q->nr == SO_SIGNAL || q->nr == SO_TIMELINE_SIGNAL) {
      d[i].f = payload_new(values[i], 0);
      if (!d[i].f) { e = -ENOMEM; break; }
    }
  }
  if (!e && w) e = wait_deps(q->t, d, n, flags, w->timeout, &w->first);
  else if (!e) for (unsigned i = 0; i < n; i++) {
    if (query_points) values[i] = query(d[i].obj->head, flags);
    else {
      attach(d[i].obj, d[i].f, timeline);
      d[i].f = NULL;
    }
  }
  release(d, n);
  pthread_mutex_unlock(&fence_lock);
  if (!e && query_points && user_write(q->m, a->points, values, n * sizeof *values)) e = -EFAULT;
  free(d);
  return e;
}

int syncobj_ioctl(struct gpu_request *q) {
  pthread_mutex_unlock(&gpu_lock);
  int e = 0;
  if (q->nr == SO_HANDLE_TO_FD || q->nr == SO_FD_TO_HANDLE) e = descriptor(q);
  else if (q->nr == SO_CREATE || q->nr == SO_DESTROY || q->nr == SO_TRANSFER) {
    if (q->nr == SO_CREATE) sync_file_reap();
    pthread_mutex_lock(&fence_lock);
    uint32_t *a = (void *)q->a;
    if (q->nr == SO_TRANSFER) e = transfer(q);
    else if (q->nr == SO_CREATE) e = create(q->slot, a[1], a);
    else if (a[1] || !lookup(q->slot, a[0])) e = -EINVAL;
    else {
      syncobj_put(handles[q->slot][a[0]]);
      handles[q->slot][a[0]] = NULL;
    }
    pthread_mutex_unlock(&fence_lock);
  } else e = array_ioctl(q);
  pthread_mutex_lock(&gpu_lock);
  return e;
}

// Allocate every output before submitting. Keep references across input
// waits and renderer calls, including when the guest closes a handle.
struct sync_exec {
  unsigned ni, no;
  struct dependency deps[];
};
struct exec_desc { uint32_t handle, flags; uint64_t point; };

void syncobj_finish(struct sync_exec *s, const struct point *submitted) {
  pthread_mutex_lock(&fence_lock);
  if (submitted) {
    for (unsigned i = 0; i < s->ni; i++)
      if (s->deps[i].reset) attach(s->deps[i].obj, NULL, 0);
    for (unsigned i = s->ni; i < s->ni + s->no; i++) {
      struct dependency *d = &s->deps[i];
      d->f->points[0] = *submitted;
      attach(d->obj, d->f, !!d->value);
      d->f = NULL;
    }
  }
  release(s->deps, s->ni + s->no);
  pthread_mutex_unlock(&fence_lock);
  free(s);
}

int syncobj_prepare(struct gpu_request *q, struct sync_exec **out, uint32_t stride,
                    uint32_t ni, uint32_t no, uint64_t in, uint64_t dst) {
  unsigned n = ni + no;
  struct sync_exec *s = calloc(1, sizeof *s + n * sizeof(struct dependency));
  struct exec_desc *desc = calloc(n, sizeof *desc);
  if (!s || !desc) { free(s); free(desc); return -ENOMEM; }
  s->ni = ni; s->no = no;
  int e = 0;
  for (unsigned i = 0; i < n; i++) {
    uint64_t base = i < ni ? in : dst;
    uint64_t addr = base + (uint64_t)(i < ni ? i : i - ni) * stride;
    size_t len = stride < sizeof *desc ? stride : sizeof *desc;
    if (addr < base || (len && user_read(q->m, addr, &desc[i], len))) { e = -EFAULT; break; }
    if (desc[i].flags > (i < ni ? 1 : 0)) { e = -EINVAL; break; }
  }
  pthread_mutex_lock(&fence_lock);
  for (unsigned i = 0; !e && i < n; i++) {
    struct dependency *d = &s->deps[i];
    d->obj = lookup(q->slot, desc[i].handle);
    if (!d->obj) { e = -ENOENT; break; }
    syncobj_get(d->obj);
    d->value = desc[i].point;
    d->reset = desc[i].flags;
    if (i >= ni && !(d->f = payload_new(d->value, 1))) e = -ENOMEM;
  }
  if (!e && ni) e = wait_deps(q->t, s->deps, ni, WAIT_ALL, INT64_MAX, NULL);
  pthread_mutex_unlock(&fence_lock);
  free(desc);
  if (e) syncobj_finish(s, NULL);
  else *out = s;
  return e;
}
