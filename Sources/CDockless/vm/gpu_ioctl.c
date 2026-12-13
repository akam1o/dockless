// Render node, dma-buf and sync file ioctls.
#include "vm.h"
#include "gpu.h"

#define CAPSET_GFXSTREAM_VULKAN 3
#define LIOC(dir, type, nr, size) (((uint64_t)(dir) << 30) | ((uint64_t)(size) << 16) | ((type) << 8) | (nr))
#define DRM_RW(nr, size) LIOC(3, 'd', nr, size)
#define DRM_W(nr, size) LIOC(1, 'd', nr, size)
#define VGPU(nr, size) DRM_RW(0x40 + (nr), size)

#define DRM_VERSION DRM_RW(0x00, 64)
#define DRM_GET_CAP DRM_RW(0x0c, 16)
#define PRIME_HANDLE_TO_FD DRM_RW(0x2d, 12)
#define PRIME_FD_TO_HANDLE DRM_RW(0x2e, 12)
#define DMA_BUF_IOCTL_SYNC LIOC(1, 'b', 0, 8)
#define DMA_BUF_IOCTL_EXPORT_SYNC_FILE LIOC(3, 'b', 2, 8)
#define DMA_BUF_IOCTL_IMPORT_SYNC_FILE LIOC(1, 'b', 3, 8)
#define DRM_GEM_CLOSE DRM_W(0x09, 8)
#define VGPU_GETPARAM VGPU(0x03, 16)
#define VGPU_GET_CAPS VGPU(0x09, 24)
#define VGPU_CONTEXT_INIT VGPU(0x0b, 16)
#define VGPU_RESOURCE_CREATE_BLOB VGPU(0x0a, 56)
#define VGPU_RESOURCE_CREATE VGPU(0x04, 56)
#define VGPU_FROM_HOST VGPU(0x06, 44)
#define VGPU_TO_HOST VGPU(0x07, 44)
#define VGPU_RESOURCE_INFO VGPU(0x05, 16)
#define VGPU_MAP VGPU(0x01, 16)
#define VGPU_EXECBUFFER VGPU(0x02, 64)
#define VGPU_WAIT VGPU(0x08, 8)

#define SYNC_IOC_MERGE LIOC(3, '>', 3, 48)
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
  uint64_t *cap = (void *)q->a;
  if (*cap == 5) { cap[1] = 3; return 0; }  // PRIME import and export
  if (*cap != 6 && *cap != 0x13 && *cap != 0x14) return -EINVAL;
  cap[1] = 1;  // TIMESTAMP_MONOTONIC, SYNCOBJ, SYNCOBJ_TIMELINE
  return 0;
}

static int io_gem_close(struct gpu_request *q) {
  return gem_close(q->slot, *(uint32_t *)q->a);
}

static int io_prime(struct gpu_request *q) {
  struct { uint32_t handle, flags; int32_t fd; } *a = (void *)q->a;
  int exporting = q->nr == (PRIME_HANDLE_TO_FD & 0xff);
  if (exporting && (a->flags & ~(02000000u | 2u))) return -EINVAL;
  pthread_mutex_unlock(&gpu_lock);
  pthread_mutex_lock(&proc_lock);
  pthread_mutex_lock(&gpu_lock);
  int e = 0, fd = -1;
  if (exporting) {
    int r = gem_resource(q->slot, a->handle);
    fd = r ? dma_export(q->p, r, a->flags) : -ENOENT;
    if (fd < 0) e = fd;
  } else {
    int h = fd_host(q->p, a->fd);
    int r = h < 0 ? 0 : dma_resource(h);
    pthread_mutex_unlock(&proc_lock);  // gpu_lock keeps the dma-buf alive through attach
    int hd = r ? gem_install(q->slot, r, 1) : h < 0 ? -EBADF : -EINVAL;
    if (hd < 0) e = hd;
    else {
      a->handle = hd;
      if (gpu.trace) fprintf(stderr, "[dockless gpu] PRIME import ctx=%d res=%d handle=%d\n", q->ctx, r, hd);
    }
    return e;
  }
  pthread_mutex_unlock(&gpu_lock);
  if (fd >= 0) e = sync_copy_out(q, fd, &a->fd, 0);
  pthread_mutex_unlock(&proc_lock);
  pthread_mutex_lock(&gpu_lock);
  return e;
}

static int io_dma_sync(struct gpu_request *q) {
  uint64_t flags = *(uint64_t *)q->a;
  return (flags & ~7ull) || !(flags & 3) ? -EINVAL : 0;  // coherent START/END, READ and/or WRITE
}

static int io_dma_file(struct gpu_request *q) {
  struct { uint32_t flags; int32_t fd; } *a = (void *)q->a;
  if (!a->flags || a->flags > 3) return -EINVAL;
  int writing = a->flags & 2;
  int importing = q->nr == (DMA_BUF_IOCTL_IMPORT_SYNC_FILE & 0xff);
  struct res *bo = &gpu.res[dma_resource(q->h)];
  struct point points[MAX_SYNC_POINTS];
  pthread_mutex_unlock(&gpu_lock);
  pthread_mutex_lock(&proc_lock);
  int n = importing ? sync_file_points(fd_host(q->p, a->fd), points) : 0;
  pthread_mutex_lock(&gpu_lock);
  pthread_mutex_lock(&fence_lock);
  int e = 0;
  if (importing) {
    struct point_set *set = writing ? &bo->writers : &bo->readers;
    e = n < 0 ? -EINVAL : points_reserve(set, n);
    if (!e) {
      for (int i = 0; i < n; i++) points_add(set, points[i]);
      dma_poll_update(bo);
    }
  } else {
    res_prune(bo);
    n = point_union(points, 0, bo->writers.points, bo->writers.n);
    if (writing && n >= 0) n = point_union(points, n, bo->readers.points, bo->readers.n);
  }
  pthread_mutex_unlock(&fence_lock);
  pthread_mutex_unlock(&gpu_lock);
  if (!importing) {
    int fd = n < 0 ? n : sync_file_create(q->p, points, n, NULL, 1);
    e = fd < 0 ? fd : sync_copy_out(q, fd, &a->fd, 0);
  }
  pthread_mutex_unlock(&proc_lock);
  pthread_mutex_lock(&gpu_lock);
  return e;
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
  if (!buf) return -ENOMEM;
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

static int resource_slot(void) {
  for (int r = 1; r < MAXRES; r++) if (!gpu.res[r].used) return r;
  return 0;
}

static int io_create_blob(struct gpu_request *q) {
  struct { uint32_t mem, flags, bo, res; uint64_t size; uint32_t pad, cmd_size; uint64_t cmd, blob_id; uint32_t hints, pad2; } *b = (void *)q->a;
  if (b->mem != 2 || (b->flags & ~7u)) return -EINVAL;  // HOST3D only (no guest handles offered)
  uint8_t *c = NULL;
  if (b->cmd_size) {
    pthread_mutex_unlock(&gpu_lock);  // guest command
    c = malloc(b->cmd_size);
    int e = !c ? -ENOMEM : user_read(q->m, b->cmd, c, b->cmd_size) ? -EFAULT : 0;
    pthread_mutex_lock(&gpu_lock);
    if (e) { free(c); return e; }
  }
  // Check both limits under gpu_lock before submitting any associated command.
  int r = resource_slot();
  if (!r || b->size > (1ull << 32) - gpu.blob_bytes) { free(c); return -ENOMEM; }
  if (c) {
    int e = gpu.renderer.submit_cmd((uint32_t)q->ctx, c, b->cmd_size);
    free(c);
    if (e) return -EINVAL;
  }
  if (gpu.renderer.create_blob((uint32_t)q->ctx, (uint32_t)r, b->mem, b->flags, b->blob_id, b->size)) return -EINVAL;
  gpu.blob_bytes += b->size;
  gpu.res[r] = (struct res){.used = 1, .size = b->size, .serial = gpu.res_next++};
  int hd = gem_install(q->slot, r, 0);
  if (hd < 0) { res_drop(r); return hd; }
  b->bo = hd;
  b->res = r;
  return 0;
}

// Packed virgl formats used by gfxstream's Vulkan guest.
static unsigned pixel_bytes(uint32_t format) {
  switch (format) {
    case 64: return 1;  // R8
    case 7: case 48: case 65: return 2;  // 565, R16, RG8
    case 66: return 3;
    case 1: case 2: case 8: case 67: case 134: return 4;
    case 94: return 8;  // RGBA16F
    default: return 0;
  }
}

static int io_resource_create(struct gpu_request *q) {
  struct { struct gpu_image image; uint32_t bo, res, size, stride; } *a = (void *)q->a;
  struct gpu_image *i = &a->image;
  unsigned bpp = pixel_bytes(i->format);
  if (!bpp || !i->width || !i->height || i->depth != 1 || i->array_size != 1 ||
      i->last_level || i->nr_samples > 1 || i->flags) return -EINVAL;
  if (i->target == 0) {
    if (i->format != 64 || i->height != 1 || i->bind != (1u << 22)) return -EINVAL;  // linear R8 buffer
  } else if (i->target != 2) return -EINVAL;
  uint64_t row = (uint64_t)i->width * bpp;
  uint64_t stride = a->stride ? a->stride : row;
  if (row > a->size || stride < row || stride * i->height > a->size) return -EINVAL;
  uint64_t bytes = CH_TRUNC(a->size + CH - 1);
  int r = resource_slot();
  if (!r || gpu.backing_bytes + bytes > (1ull << 30)) return -ENOMEM;
  struct gpu_layout l = {*i, a->size, (uint32_t)stride, bpp};
  if (gpu.renderer.resource_create(r, &l)) return -ENOMEM;
  if (gpu.trace) fprintf(stderr, "[dockless gpu] RESOURCE_CREATE ctx=%d res=%d target=%u format=%u bind=%#x %ux%u stride=%u size=%u\n",
                         q->ctx, r, i->target, i->format, i->bind, i->width, i->height, l.stride, a->size);
  gpu.backing_bytes += bytes;
  gpu.res[r] = (struct res){.used = 1, .size = a->size, .layout = l, .serial = gpu.res_next++};
  int hd = gem_install(q->slot, r, 0);
  if (hd < 0) { res_drop(r); return hd; }
  a->bo = hd;
  a->res = r;
  return 0;
}

static int io_resource_info(struct gpu_request *q) {
  uint32_t *ri = (void *)q->a;
  int r = gem_resource(q->slot, ri[0]);
  if (!r) return -ENOENT;
  ri[1] = r; ri[2] = (uint32_t)gpu.res[r].size; ri[3] = gpu.res[r].layout.size ? 0 : 2;
  return 0;
}

static int io_map(struct gpu_request *q) {
  uint32_t hd = *(uint32_t *)(q->a + 8);
  if (!gem_resource(q->slot, hd)) return -ENOENT;
  *(uint64_t *)q->a = (uint64_t)hd << 32;  // the offset mmap takes
  return 0;
}

static int wait_idle(struct gpu_request *q, int r, int nowait) {
  struct res *bo = &gpu.res[r];
  uint64_t serial = bo->serial;
  while (bo->serial == serial) {  // recheck all rings after sleeping, including later submissions
    pthread_mutex_lock(&fence_lock);
    res_prune(bo);
    pthread_mutex_unlock(&fence_lock);
    if (!bo->writers.n && !bo->readers.n) break;
    if (nowait) return -EBUSY;
    struct point f = bo->writers.n ? bo->writers.points[0] : bo->readers.points[0];
    pthread_mutex_unlock(&gpu_lock);
    int e = fence_wait(q->t, f);
    pthread_mutex_lock(&gpu_lock);
    if (e) return e;
  }
  return 0;
}

static int io_wait(struct gpu_request *q) {
  uint32_t *a = (void *)q->a;
  int r = gem_resource(q->slot, a[0]);
  return r ? wait_idle(q, r, a[1] & 1) : -ENOENT;
}

static int io_transfer(struct gpu_request *q) {
  struct gpu_transfer *t = (void *)q->a;
  int r = gem_resource(q->slot, t->handle);
  if (!r) return -ENOENT;
  struct res *bo = &gpu.res[r];
  struct gpu_layout *l = &bo->layout;
  struct gpu_box *b = &t->box;
  // Linux only permits explicit transfer pitches on HOST3D blobs.
  if (!l->size || t->level || t->stride || t->layer_stride || b->z || b->d != 1 ||
      !b->w || !b->h || b->x >= l->image.width || b->w > l->image.width - b->x ||
      b->y >= l->image.height || b->h > l->image.height - b->y) return -EINVAL;
  uint64_t span = (uint64_t)(b->h - 1) * l->stride + b->w * l->bpp;
  if (gpu_box_offset(l, t) + span > l->size) return -EINVAL;

  // gfxstream finishes the copy before returning. Serialize it with new
  // submissions, revalidating the handle after waiting for older work.
  uint64_t serial = bo->serial;
  int e = wait_idle(q, r, 0);
  if (e) return e;
  if (bo->serial != serial || gem_resource(q->slot, t->handle) != r) return -ENOENT;
  int write = q->nr == (VGPU_TO_HOST & 0xff);
  return gpu.renderer.transfer(q->ctx, r, write, t) ? -EINVAL : 0;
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
  uint32_t *bos;
  int fd, host, ringed, added_timeline;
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
int sync_copy_out(struct gpu_request *q, int fd, int32_t *result, int e) {
  if (gpu_dead()) e = -EIO;
  if (!e) {
    *result = fd;
    e = copy_out(q);
  }
  q->skip_out = 1;
  if (e) fd_drop(q->p, fd);
  return e;
}

static int io_merge(struct gpu_request *q) {
  struct { char name[32]; int32_t fd2, fence; uint32_t flags, pad; } *m = (void *)q->a;
  if (m->flags || m->pad) return -EINVAL;
  m->name[sizeof m->name - 1] = 0;
  struct point points[2 * MAX_SYNC_POINTS];
  pthread_mutex_unlock(&gpu_lock);
  pthread_mutex_lock(&proc_lock);
  int n = sync_file_points(q->h, points);
  int n2 = n < 0 ? n : sync_file_points(fd_host(q->p, m->fd2), points + n);
  int fd = n2 < 0 ? n2 : sync_file_create(q->p, points, n + n2, m->name, 1);
  int e = fd < 0 ? fd : sync_copy_out(q, fd, &m->fence, 0);
  pthread_mutex_unlock(&proc_lock);
  pthread_mutex_lock(&gpu_lock);
  return e;
}

static int exec_reserve(struct gpu_request *q, struct submission *s) {
  if (!(s->x->flags & 2) && !s->x->nbos && !s->x->n_out) return 0;
  int e = 0;
  pthread_mutex_lock(&fence_lock);
  for (uint32_t i = 0; i < s->x->nbos; i++) {
    int r = gem_resource(q->slot, s->bos[i]);
    if (!r) { e = -ENOENT; break; }
    s->bos[i] = r;
    e = points_reserve(&gpu.res[r].writers, 1);
    if (e) break;
  }
  if (!e) e = fence_reserve(&s->f, &s->added_timeline);
  pthread_mutex_unlock(&fence_lock);
  if (!e && (s->x->flags & 2)) {
    s->fd = sync_file_create(q->p, &s->f, 1, NULL, 1);
    if (s->fd < 0) e = s->fd;
  }
  return e;
}

static int exec_submit(struct gpu_request *q, struct submission *s) {
  uint32_t ctx = (uint32_t)q->ctx;
  if (gpu.renderer.submit_cmd(ctx, s->cmd, s->x->size)) return -EINVAL;
  struct point *f = &s->f;
  if (f->id && gpu.renderer.create_fence(ctx, f->ring, s->ringed, f->id) &&
      gpu.renderer.create_fence(ctx, f->ring, s->ringed, f->id)) {
    if (gpu_dead()) return -EIO;
    // The commands ran. A later callback covers this id too. Only ring timelines
    // retire automatically at context destruction, so remember the global submitter.
    if (!warned) fprintf(stderr, "[dockless gpu] no fence for submitted work; completing at the next fence or context end\n");
    warned = 1;
    if (!s->ringed) {
      f->slot = q->slot;
      if (s->fd >= 0) fence_set_slot(s->host, q->slot);
    }
  }
  return 0;
}

static void exec_commit(struct submission *s) {
  pthread_mutex_lock(&fence_lock);
  for (uint32_t i = 0; i < s->x->nbos; i++) {
    struct res *bo = &gpu.res[s->bos[i]];
    points_add(&bo->writers, s->f);
    if (bo->dma.files) dma_poll_update(bo);
  }
  pthread_mutex_unlock(&fence_lock);
}

static int io_execbuffer(struct gpu_request *q) {
  struct exec_args *x = (void *)q->a;
  if (x->nbos > MAXRES || ((x->flags & 4) && x->ring > UINT8_MAX)) return -EINVAL;
  if (x->flags & ~7u || x->n_in > MAX_SYNCOBJ_ARRAY || x->n_out > MAX_SYNCOBJ_ARRAY) return -EINVAL;
  struct submission s = {.x = x, .fd = -1, .ringed = !!(x->flags & 4)};
  s.f = (struct point){s.ringed ? (uint32_t)q->ctx : 0, s.ringed ? x->ring : 0, 0, -1};

  pthread_mutex_unlock(&gpu_lock);  // wait, guest copies and fd table
  int e = x->flags & 1 ? sync_file_wait(q->t, x->fence_fd) : 0;
  struct sync_exec *deps = NULL;
  if (!e) e = exec_copy(q, &s);
  if (!e && (x->n_in || x->n_out))
    e = syncobj_prepare(q, &deps, x->so_stride, x->n_in, x->n_out, x->in, x->out);
  if (!e) {
    if (x->flags & 2) pthread_mutex_lock(&proc_lock);
    pthread_mutex_lock(&gpu_lock);
    e = exec_reserve(q, &s);
    // Keep the number reserved and the pipe private until copyout. Pin the
    // table across exit or exec unsharing it while the renderer runs.
    files_t *files = NULL;
    if (s.fd >= 0) {
      files = q->p->files;
      files->users++;
      s.host = files->host[s.fd];
      files->host[s.fd] = FD_RESERVED;
    }
    if (x->flags & 2) pthread_mutex_unlock(&proc_lock);
    if (!e) e = exec_submit(q, &s);
    if (!e) exec_commit(&s);
    else if (s.added_timeline) fence_cancel();
    if (deps) syncobj_finish(deps, e ? NULL : &s.f);
    pthread_mutex_unlock(&gpu_lock);
    if (files) {
      pthread_mutex_lock(&proc_lock);
      if (files == q->p->files) {
        files->host[s.fd] = s.host;
        e = sync_copy_out(q, s.fd, &x->fence_fd, e);
      } else {
        files->host[s.fd] = -1;
        href_put(s.host);
        e = -EBADF;
      }
      files_put(files);
      pthread_mutex_unlock(&proc_lock);
    }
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
  ENTRY(DRM_RW(SO_CREATE, 8), syncobj_ioctl, 0),
  ENTRY(DRM_RW(SO_DESTROY, 8), syncobj_ioctl, 0),
  ENTRY(DRM_RW(SO_HANDLE_TO_FD, 16), syncobj_ioctl, 0),
  ENTRY(DRM_RW(SO_FD_TO_HANDLE, 16), syncobj_ioctl, 0),
  ENTRY(DRM_RW(SO_WAIT, 40), syncobj_ioctl, 0),
  ENTRY(DRM_RW(SO_RESET, 16), syncobj_ioctl, 0),
  ENTRY(DRM_RW(SO_SIGNAL, 16), syncobj_ioctl, 0),
  ENTRY(DRM_RW(SO_TIMELINE_WAIT, 48), syncobj_ioctl, 0),
  ENTRY(DRM_RW(SO_QUERY, 24), syncobj_ioctl, 0),
  ENTRY(DRM_RW(SO_TRANSFER, 32), syncobj_ioctl, 0),
  ENTRY(DRM_RW(SO_TIMELINE_SIGNAL, 24), syncobj_ioctl, 0),
  ENTRY(PRIME_HANDLE_TO_FD, io_prime, 0),
  ENTRY(PRIME_FD_TO_HANDLE, io_prime, 0),
  ENTRY(DRM_VERSION, io_version, 0),
  ENTRY(DRM_GET_CAP, io_get_cap, 0),
  ENTRY(DRM_GEM_CLOSE, io_gem_close, 0),
  ENTRY(VGPU_GETPARAM, io_getparam, 0),
  ENTRY(VGPU_GET_CAPS, io_get_caps, 0),
  ENTRY(VGPU_CONTEXT_INIT, io_context_init, 0),
  ENTRY(VGPU_RESOURCE_CREATE_BLOB, io_create_blob, NEED_CTX),
  ENTRY(VGPU_RESOURCE_CREATE, io_resource_create, NEED_CTX),
  ENTRY(VGPU_FROM_HOST, io_transfer, NEED_CTX),
  ENTRY(VGPU_TO_HOST, io_transfer, NEED_CTX),
  ENTRY(VGPU_RESOURCE_INFO, io_resource_info, 0),
  ENTRY(VGPU_MAP, io_map, 0),
  ENTRY(VGPU_EXECBUFFER, io_execbuffer, NEED_CTX),
  ENTRY(VGPU_WAIT, io_wait, 0)
};
static const struct gpu_cmd sync_cmd[] = {
  ENTRY(SYNC_IOC_MERGE, io_merge, 0),
  ENTRY(SYNC_IOC_FILE_INFO, sync_file_info, 0)
};

static const struct gpu_cmd dma_cmd[] = {
  ENTRY(DMA_BUF_IOCTL_SYNC, io_dma_sync, 0),
  ENTRY(DMA_BUF_IOCTL_EXPORT_SYNC_FILE, io_dma_file, 0),
  ENTRY(DMA_BUF_IOCTL_IMPORT_SYNC_FILE, io_dma_file, 0)
};

// DRM structs grow at the tail. A 48-byte CREATE_BLOB supplies zero hints to the 56-byte handler.
// Sync files require the exact command, including direction and size.
static const struct gpu_cmd *lookup(uint64_t req) {
  unsigned nr = req & 0xff;
  if (((req >> 8) & 0xff) == 'd') return drm_cmd[nr].handler ? &drm_cmd[nr] : NULL;
  if (((req >> 8) & 0xff) == 'b')
    return nr < sizeof dma_cmd / sizeof *dma_cmd && dma_cmd[nr].cmd == req ? &dma_cmd[nr] : NULL;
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
  if (gpu_state_load() <= 0 || (type != 'd' && type != '>' && type != 'b')) return 0;
  uint64_t t0 = gpu.trace ? mono_ns() : 0;
  struct gpu_request q = {.t = t, .p = t->proc, .m = t->mm, .arg = arg, .nr = req & 0xff};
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
  int dma = !node && dma_resource(q.h);
  if (!node) q.slot = dma ? 0 : sync_file_slot(q.h);
  int handled = q.slot >= 0;
  if (handled && gpu_dead()) e = -EIO;
  if (handled && !e) {
    if (node) q.ctx = gpu_context(q.slot);
    if (!cmd || type != (node ? 'd' : dma ? 'b' : '>')) {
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
  *r = gpu_dead() ? -EIO : e;
  if (gpu.trace) trace_req(req, t0);
  return 1;
}
