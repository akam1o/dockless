// Render node and sync file ioctls.
#include "vm.h"
#include "gpu.h"

#define CAPSET_GFXSTREAM_VULKAN 3
#define LIOC(dir, type, nr, size) (((uint64_t)(dir) << 30) | ((uint64_t)(size) << 16) | ((type) << 8) | (nr))
#define DRM_RW(nr, size) LIOC(3, 'd', nr, size)
#define DRM_W(nr, size) LIOC(1, 'd', nr, size)
#define VGPU(nr, size) DRM_RW(0x40 + (nr), size)

#define DRM_VERSION DRM_RW(0x00, 64)
#define DRM_GET_CAP DRM_RW(0x0c, 16)
#define DRM_GEM_CLOSE DRM_W(0x09, 8)
#define VGPU_GETPARAM VGPU(0x03, 16)
#define VGPU_GET_CAPS VGPU(0x09, 24)
#define VGPU_CONTEXT_INIT VGPU(0x0b, 16)
#define VGPU_RESOURCE_CREATE_BLOB VGPU(0x0a, 56)
#define VGPU_RESOURCE_INFO VGPU(0x05, 16)
#define VGPU_MAP VGPU(0x01, 16)
#define VGPU_EXECBUFFER VGPU(0x02, 64)
#define VGPU_WAIT VGPU(0x08, 8)

#define SYNC_IOC_FILE_INFO LIOC(3, '>', 4, 56)

// (DOCKLESS_GPU_TRACE) each request's count and time, said every five seconds
static pthread_mutex_t tr_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t tr_n[64], tr_ns[64], tr_last;
static void trace_req(uint64_t req, uint64_t t0) {
  pthread_mutex_lock(&tr_lock);
  uint64_t now = mono_ns();
  int i = (int)(req & 0x3f);
  tr_n[i]++; tr_ns[i] += now - t0;
  if (now - tr_last > 5000000000ull) {
    tr_last = now;
    for (int k = 0; k < 64; k++) {
      uint64_t n = tr_n[k], ns = tr_ns[k];
      tr_n[k] = tr_ns[k] = 0;
      if (n) fprintf(stderr, "[dockless gpu] req %#x: %llu, %.1f ms\n", k, (unsigned long long)n, ns / 1e6);
    }
  }
  pthread_mutex_unlock(&tr_lock);
}

static int warned;
void gpu_ioctl_reset(void) {
  memset(tr_n, 0, sizeof tr_n);
  memset(tr_ns, 0, sizeof tr_ns);
  tr_last = warned = 0;
}

// Indirect results live in guest memory.
static int put_guest(struct gpu_request *q, uint64_t addr, const void *buf, size_t size) {
  pthread_mutex_unlock(&gpu_lock);
  int e = user_write(q->m, addr, buf, size);
  pthread_mutex_lock(&gpu_lock);
  return e ? -EFAULT : 0;
}

static int io_version(struct gpu_request *q) {
  struct { int32_t maj, min, pl, pad; uint64_t name_len, name, date_len, date, desc_len, desc; } *v = (void *)q->a;
  v->maj = 0; v->min = 1; v->pl = 0;
  const char *s[3] = {"virtio_gpu", "0", "virtio GPU (dockless)"};
  uint64_t *len[3] = {&v->name_len, &v->date_len, &v->desc_len}, ptr[3] = {v->name, v->date, v->desc};
  for (int i = 0; i < 3; i++) {
    size_t n = strlen(s[i]);
    if (ptr[i] && *len[i] && put_guest(q, ptr[i], s[i], n < *len[i] ? n : *len[i])) return -EFAULT;
    *len[i] = n;
  }
  return 0;
}

static int io_get_cap(struct gpu_request *q) {
  (void)q;
  return -EINVAL;  // DRM_IOCTL_GET_CAP: none
}

static int io_gem_close(struct gpu_request *q) {
  uint32_t hd = *(uint32_t *)q->a;
  if (!gem_live(q->h, hd)) return -EINVAL;
  gpu.res[hd].gem = 0;
  if (q->ctx) gpu.renderer.ctx_detach_resource((uint32_t)q->ctx, hd);  // mmaps keep the blob, not its attachment
  res_drop((int)hd);
  return 0;
}

static int io_getparam(struct gpu_request *q) {
  uint64_t prm = *(uint64_t *)q->a, val;
  switch (prm) {
    case 1: case 2: case 3: case 4: case 6: val = 1; break;  // 3D, capset fix, blobs, host-visible, context init
    case 5: case 8: case 9: case 10: val = 0; break;  // cross-device, debug names, fence passing, guest handles
    case 7: val = 1u << CAPSET_GFXSTREAM_VULKAN; break;
    default: return -EINVAL;
  }
  int32_t v32 = (int32_t)val;  // (Linux writes an int)
  return put_guest(q, *(uint64_t *)(q->a + 8), &v32, 4);
}

static int io_get_caps(struct gpu_request *q) {
  struct { uint32_t id, ver; uint64_t addr; uint32_t size, pad; } *c = (void *)q->a;
  uint32_t maxv = 0, size = 0;
  if (c->id != CAPSET_GFXSTREAM_VULKAN) return -EINVAL;
  gpu.renderer.get_cap_set(c->id, &maxv, &size);
  uint8_t *buf = calloc(1, size ? size : 1);
  gpu.renderer.fill_caps(c->id, c->ver, buf);
  int e = put_guest(q, c->addr, buf, size < c->size ? size : c->size);
  free(buf);
  return e;
}

static int io_context_init(struct gpu_request *q) {
  struct { uint32_t n, pad; uint64_t params; } *ci = (void *)q->a;
  if (q->ctx) return -EEXIST;
  int e = 0;
  pthread_mutex_unlock(&gpu_lock);  // parameters and name in guest memory
  uint32_t capset = 0;
  char name[64] = "";
  for (uint32_t i = 0; i < ci->n && i < 8; i++) {
    uint64_t pv[2];
    if (user_read(q->m, ci->params + 16 * i, pv, 16)) { e = -EFAULT; break; }
    if (pv[0] == 1) capset = (uint32_t)pv[1];
    else if (pv[0] == 4 && (e = user_str(q->m, pv[1], name, sizeof name))) break;
  }
  pthread_mutex_lock(&gpu_lock);
  if (e) return e;
  if (gpu_context(q->slot)) return -EEXIST;  // another init during the copy
  if (capset != CAPSET_GFXSTREAM_VULKAN) return -EINVAL;
  return gpu_context_create(q->slot, name, capset);
}

static int io_create_blob(struct gpu_request *q) {
  struct { uint32_t mem, flags, bo, res; uint64_t size; uint32_t pad, cmd_size; uint64_t cmd, blob_id; uint32_t hints, pad2; } *b = (void *)q->a;
  if (b->mem != 2) return -EINVAL;  // HOST3D only (no guest handles offered)
  if (b->size > (1ull << 32)) return -EINVAL;  // MAP leaves 32 bits for the offset in the blob
  if (b->cmd_size) {
    pthread_mutex_unlock(&gpu_lock);  // guest command
    uint8_t *c = malloc(b->cmd_size);
    int e = !c ? -ENOMEM : user_read(q->m, b->cmd, c, b->cmd_size) ? -EFAULT : 0;
    pthread_mutex_lock(&gpu_lock);
    if (!e && gpu.renderer.submit_cmd((uint32_t)q->ctx, c, b->cmd_size)) e = -EINVAL;
    free(c);
    if (e) return e;
  }
  int r;
  for (r = 1; r < MAXRES && gpu.res[r].used; r++) {}
  if (r == MAXRES) return -ENOMEM;
  if (gpu.renderer.create_blob((uint32_t)q->ctx, (uint32_t)r, b->mem, b->flags, b->blob_id, b->size)) return -EINVAL;
  gpu.res[r] = (struct res){.used = 1, .owner = q->h, .gem = 1, .size = b->size, .serial = gpu.res_next++};
  b->bo = b->res = (uint32_t)r;
  return 0;
}

static int io_resource_info(struct gpu_request *q) {
  uint32_t *ri = (void *)q->a;
  if (!gem_live(q->h, ri[0])) return -ENOENT;
  ri[1] = ri[0]; ri[2] = (uint32_t)gpu.res[ri[0]].size; ri[3] = 2;
  return 0;
}

static int io_map(struct gpu_request *q) {
  uint32_t hd = *(uint32_t *)(q->a + 8);
  if (!gem_live(q->h, hd)) return -ENOENT;
  *(uint64_t *)q->a = (uint64_t)hd << 32;  // the offset mmap takes
  return 0;
}

static int io_wait(struct gpu_request *q) {
  uint32_t hd = ((uint32_t *)q->a)[0], fl = ((uint32_t *)q->a)[1];
  if (!gem_live(q->h, hd)) return -ENOENT;
  struct res *bo = &gpu.res[hd];
  uint64_t serial = bo->serial;
  while (bo->serial == serial) {  // recheck all rings after sleeping, including later submissions
    pthread_mutex_lock(&fence_lock);
    res_prune(bo);
    pthread_mutex_unlock(&fence_lock);
    if (!bo->nbusy) break;
    if (fl & 1) return -EBUSY;
    struct point f = bo->busy[0];
    pthread_mutex_unlock(&gpu_lock);
    int e = fence_wait(q->t, f);
    pthread_mutex_lock(&gpu_lock);
    if (e) return e;
  }
  return 0;
}

struct exec_args {
  uint32_t flags, size;
  uint64_t cmd, bos;
  uint32_t nbos;
  int32_t fence_fd;
  uint32_t ring, so_stride, n_in, n_out;
  uint64_t in, out;
};
struct submission {
  struct exec_args *x;
  uint8_t *cmd;
  uint32_t *bos, prepared;
  int pp[2], fd, ringed, added_timeline;
  struct point f;
};

static int exec_copy(struct gpu_request *q, struct submission *s) {
  struct exec_args *x = s->x;
  size_t bytes = x->nbos * sizeof(uint32_t);
  s->cmd = malloc(x->size ? x->size : 1);
  s->bos = bytes ? malloc(bytes) : NULL;
  if (!s->cmd || (bytes && !s->bos)) return -ENOMEM;
  if (user_read(q->m, x->cmd, s->cmd, x->size) || (bytes && user_read(q->m, x->bos, s->bos, bytes))) return -EFAULT;
  return 0;
}

static int copy_out(struct gpu_request *q) {
  return q->out && user_write(q->m, q->arg, q->a, q->out) ? -EFAULT : 0;
}

// proc_lock keeps the fd private through copyout.
static int exec_open(struct gpu_request *q, struct submission *s) {
  int e = sys_pipe_obj(s->pp, 02000000, NULL);
  if (e) return e;
  pthread_mutex_lock(&proc_lock);
  s->fd = fd_adopt(q->p, s->pp[0], 0);
  if (s->fd >= 0) return 0;
  close(s->pp[1]);
  pthread_mutex_unlock(&proc_lock);
  return s->fd;
}
static int exec_install(struct gpu_request *q, struct submission *s, int e) {
  if (s->pp[1] >= 0) close(s->pp[1]);
  if (!e) {
    s->x->fence_fd = s->fd;
    e = copy_out(q);
  }
  q->skip_out = 1;
  if (e) fd_drop(q->p, s->fd);  // gpu_closed drops the fence too
  pthread_mutex_unlock(&proc_lock);
  return e;
}

static int exec_reserve(struct gpu_request *q, struct submission *s) {
  if (s->fd < 0 && !s->x->nbos) return 0;
  int e = 0;
  pthread_mutex_lock(&fence_lock);
  for (uint32_t i = 0; i < s->x->nbos; i++) {
    uint32_t hd = s->bos[i];
    if (!gem_live(q->h, hd)) { e = -ENOENT; break; }
    if (res_prepare(&gpu.res[hd], s->f.ctx, s->f.ring) < 0) { e = -ENOMEM; break; }
    s->prepared++;
  }
  if (!e) e = fence_reserve(&s->f, s->pp[0], s->pp[1], &s->added_timeline);
  if (!e) s->pp[1] = -1;  // the fence owns it
  pthread_mutex_unlock(&fence_lock);
  return e;
}

static int exec_submit(struct gpu_request *q, struct submission *s) {
  uint32_t ctx = (uint32_t)q->ctx;
  if (gpu.renderer.submit_cmd(ctx, s->cmd, s->x->size)) return -EINVAL;
  struct point *f = &s->f;
  if (f->id && gpu.renderer.create_fence(ctx, f->ring, s->ringed, f->id) &&
      gpu.renderer.create_fence(ctx, f->ring, s->ringed, f->id)) {
    // The commands ran. A later callback covers this id too. Only ring timelines
    // retire automatically at context destruction, so remember the global submitter.
    if (!warned) fprintf(stderr, "[dockless gpu] no fence for submitted work; completing at the next fence or context end\n");
    warned = 1;
    if (!s->ringed) {
      f->slot = q->slot;
      if (s->fd >= 0) fence_set_slot(s->pp[0], q->slot);
    }
  }
  return 0;
}

static void exec_rollback(struct submission *s) {
  // Undo new placeholders, including duplicate handles. Existing points kept their ids.
  for (uint32_t i = 0; i < s->prepared; i++) {
    struct res *bo = &gpu.res[s->bos[i]];
    if (bo->nbusy && !bo->busy[bo->nbusy - 1].id) bo->nbusy--;
  }
  if (s->added_timeline) fence_cancel();
}
static void exec_commit(struct submission *s) {
  for (uint32_t i = 0; i < s->prepared; i++) {
    struct res *bo = &gpu.res[s->bos[i]];
    bo->busy[bo->nbusy - 1] = s->f;
  }
}

static int io_execbuffer(struct gpu_request *q) {
  struct exec_args *x = (void *)q->a;
  if (x->nbos > MAXRES || ((x->flags & 4) && x->ring > UINT8_MAX)) return -EINVAL;
  if (x->flags & ~7u || x->n_in || x->n_out) return -EINVAL;
  struct submission s = {.x = x, .pp = {-1, -1}, .fd = -1, .ringed = !!(x->flags & 4)};
  s.f = (struct point){s.ringed ? (uint32_t)q->ctx : 0, s.ringed ? x->ring : 0, 0, -1};

  pthread_mutex_unlock(&gpu_lock);  // wait, guest copies and fd table
  int e = x->flags & 1 ? sync_file_wait(q->t, x->fence_fd) : 0;
  if (!e) e = exec_copy(q, &s);
  if (!e && (x->flags & 2)) e = exec_open(q, &s);
  if (!e) {
    pthread_mutex_lock(&gpu_lock);
    e = exec_reserve(q, &s);
    if (!e) e = exec_submit(q, &s);
    if (e) exec_rollback(&s);
    else exec_commit(&s);
    pthread_mutex_unlock(&gpu_lock);
    if (s.fd >= 0) e = exec_install(q, &s, e);
  }
  free(s.bos); free(s.cmd);
  pthread_mutex_lock(&gpu_lock);
  return e;
}

// Handlers enter and return with gpu_lock held, returning 0 or -errno.
// Drop it for guest memory, proc_lock and waits. Never call the renderer under fence_lock.
struct gpu_cmd {
  uint32_t cmd;
  int (*handler)(struct gpu_request *);
  unsigned flags;
};
enum { NEED_CTX = 1 };
#define ENTRY(cmd, fn, flags) [(cmd) & 0xff] = {cmd, fn, flags}
static const struct gpu_cmd drm_cmd[256] = {
  ENTRY(DRM_VERSION, io_version, 0),
  ENTRY(DRM_GET_CAP, io_get_cap, 0),
  ENTRY(DRM_GEM_CLOSE, io_gem_close, 0),
  ENTRY(VGPU_GETPARAM, io_getparam, 0),
  ENTRY(VGPU_GET_CAPS, io_get_caps, 0),
  ENTRY(VGPU_CONTEXT_INIT, io_context_init, 0),
  ENTRY(VGPU_RESOURCE_CREATE_BLOB, io_create_blob, NEED_CTX),
  ENTRY(VGPU_RESOURCE_INFO, io_resource_info, 0),
  ENTRY(VGPU_MAP, io_map, 0),
  ENTRY(VGPU_EXECBUFFER, io_execbuffer, NEED_CTX),
  ENTRY(VGPU_WAIT, io_wait, 0)
};
static const struct gpu_cmd sync_cmd[] = {
  ENTRY(SYNC_IOC_FILE_INFO, sync_file_info, 0)
};

// DRM structs grow at the tail. A 48-byte CREATE_BLOB supplies zero hints to the 56-byte handler.
// Sync files require the exact command, including direction and size.
static const struct gpu_cmd *lookup(uint64_t req) {
  unsigned nr = req & 0xff;
  if (((req >> 8) & 0xff) == 'd') return drm_cmd[nr].handler ? &drm_cmd[nr] : NULL;
  return nr < sizeof sync_cmd / sizeof *sync_cmd && sync_cmd[nr].cmd == req ? &sync_cmd[nr] : NULL;
}

static int copy_in(struct gpu_request *q, uint64_t req, const struct gpu_cmd *cmd) {
  size_t sz = (req >> 16) & 0x3fff;
  if (sz > sizeof q->a) return -EFAULT;
  unsigned dir = 3;
  if (cmd) {
    size_t ksz = (cmd->cmd >> 16) & 0x3fff;
    if (sz > ksz) sz = ksz;
    dir = (req & cmd->cmd) >> 30;
  }
  if (dir & 2) q->out = sz;
  return (dir & 1) && sz && user_read(q->m, q->arg, q->a, sz) ? -EFAULT : 0;
}

// vm/syscall.c's ioctl: 1 if answered, *r the result.
int gpu_ioctl(vtask_t *t, int g, uint64_t req, uint64_t arg, int64_t *r) {
  unsigned type = (req >> 8) & 0xff;
  if (gpu_state_load() <= 0 || (type != 'd' && type != '>')) return 0;
  uint64_t t0 = gpu.trace ? mono_ns() : 0;
  struct gpu_request q = {.t = t, .p = t->proc, .m = t->mm, .arg = arg};
  pthread_mutex_lock(&proc_lock);
  q.h = fd_host(q.p, g);
  href_get(q.h);  // keep the node (and its context) or sync file alive across guest copies
  pthread_mutex_unlock(&proc_lock);
  if (q.h < 0) return 0;

  // Copy before checking the fd kind: a bad argument takes precedence over ENOTTY.
  const struct gpu_cmd *cmd = lookup(req);
  int e = copy_in(&q, req, cmd);
  pthread_mutex_lock(&gpu_lock);
  res_reap();
  q.slot = gfd_of(q.h);
  int node = q.slot >= 0;
  if (!node) q.slot = sync_file_slot(q.h);
  int handled = q.slot >= 0;
  if (handled && !e) {
    if (node) q.ctx = gpu_context(q.slot);
    if (!cmd || type != (node ? 'd' : '>')) {
      if (node) unsupported_note(U_IOCTL, (int64_t)req, 0);
      e = -ENOTTY;
    } else if ((cmd->flags & NEED_CTX) && !q.ctx) e = -EINVAL;
    else e = cmd->handler(&q);
  }
  pthread_mutex_unlock(&gpu_lock);
  pthread_mutex_lock(&proc_lock);
  href_put(q.h);
  pthread_mutex_unlock(&proc_lock);
  if (!handled) return 0;
  if (!e && !q.skip_out) e = copy_out(&q);
  *r = e;
  if (gpu.trace) trace_req(req, t0);
  return 1;
}
