// gfxstream's renderer on KosmicKrisp, loaded from the engine's --gpu-dir.
#include "gpu.h"
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/uio.h>

// virtio-gpu-gfxstream-renderer.h
struct sr_param { uint64_t key, value; };
struct sr_fence { uint32_t flags; uint64_t fence_id; uint32_t ctx_id; uint8_t ring_idx; };
struct sr_debug { uint32_t debug_type; const char *message; };
struct sr_command { uint32_t ctx_id, cmd_size; uint8_t *cmd; uint32_t num_in_fences; void *fences; };
struct sr_resource { uint32_t handle; struct gpu_image image; };
struct sr_blob { uint32_t blob_mem, blob_flags; uint64_t blob_id, size; };
#define SR_PARAM_USER_DATA 1
#define SR_PARAM_RENDERER_FLAGS 2
#define SR_PARAM_FENCE_CALLBACK 3
#define SR_PARAM_DEBUG_CALLBACK 6
#define SR_PARAM_RENDERER_FEATURES 11
#define SR_FLAGS_USE_VK (1 << 5)
#define SR_FLAG_FENCE 1
#define SR_FLAG_FENCE_RING_IDX 2
static struct {
  int (*init)(struct sr_param *, uint64_t);
  void (*get_cap_set)(uint32_t, uint32_t *, uint32_t *);
  void (*fill_caps)(uint32_t, uint32_t, void *);
  int (*context_create)(uint32_t, uint32_t, const char *, uint32_t);
  void (*context_destroy)(uint32_t);
  void (*ctx_attach_resource)(int ctx_id, int res_handle);
  void (*ctx_detach_resource)(int ctx_id, int res_handle);
  int (*submit_cmd)(struct sr_command *);
  int (*create_blob)(uint32_t, uint32_t, const struct sr_blob *, const struct iovec *, uint32_t, const void *);
  int (*resource_create)(struct sr_resource *, struct iovec *, uint32_t);
  int (*resource_attach_iov)(int, struct iovec *, int);
  void (*resource_detach_iov)(int, struct iovec **, int *);
  int (*transfer_read_iov)(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, struct gpu_box *, uint64_t, struct iovec *, int);
  int (*transfer_write_iov)(uint32_t, uint32_t, int, uint32_t, uint32_t, struct gpu_box *, uint64_t, struct iovec *, unsigned);
  int (*resource_map)(uint32_t, void **, uint64_t *);
  int (*resource_unmap)(uint32_t);
  void (*resource_unref)(uint32_t);
  int (*create_fence)(const struct sr_fence *);
} sr;

static gpu_done_fn fence_done;
static int debug_log;
static void fence_cb(void *u, struct sr_fence *f) {
  (void)u;
  fence_done(f->ctx_id, f->ring_idx, !!(f->flags & SR_FLAG_FENCE_RING_IDX), f->fence_id);
}
// KosmicKrisp has no instance layers, so gfxstream reports Vulkan 1.0 "missing" at every start.
static int startup_noise(const char *m) {
  return strstr(m, "vkEnumerateInstanceLayerProperties not found") || strstr(m, "Vulkan 1.0 APIs missing");
}
static void debug_cb(void *u, struct sr_debug *d) {
  (void)u;
  if (debug_log || (d->debug_type <= 2 && !startup_noise(d->message))) fprintf(stderr, "[dockless gpu] %s\n", d->message);
}

static void attach(uint32_t ctx, uint32_t res) { sr.ctx_attach_resource((int)ctx, (int)res); }
static void detach(uint32_t ctx, uint32_t res) { sr.ctx_detach_resource((int)ctx, (int)res); }
static int submit(uint32_t ctx, const void *cmd, uint32_t size) {
  struct sr_command c = {ctx, size, (uint8_t *)cmd, 0, NULL};
  return sr.submit_cmd(&c);
}
static int create_blob(uint32_t ctx, uint32_t res, uint32_t mem, uint32_t flags, uint64_t id, uint64_t size) {
  struct sr_blob b = {mem, flags, id, size};
  return sr.create_blob(ctx, res, &b, NULL, 0, NULL);
}
// mmap rounds the allocation to a host page. Only the requested bytes
// belong to gfxstream. Keep them attached across engine map rollbacks.
static struct backing {
  struct gpu_layout layout;
  struct iovec iov;
} backings[MAXRES];

static int resource_create(uint32_t res, const struct gpu_layout *l) {
  struct sr_resource args = {res, l->image};
  void *p = mmap(NULL, l->size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANON, -1, 0);
  if (p == MAP_FAILED) return -1;
  if (!sr.resource_create(&args, NULL, 0)) {
    backings[res] = (struct backing){*l, {p, l->size}};
    if (!sr.resource_attach_iov(res, &backings[res].iov, 1)) return 0;
    sr.resource_unref(res);
    backings[res] = (struct backing){0};
  }
  munmap(p, l->size);
  return -1;
}
static int resource_map(uint32_t res, void **p, uint64_t *size) {
  struct iovec v = backings[res].iov;
  if (!v.iov_base) return sr.resource_map(res, p, size);
  *p = v.iov_base;
  *size = v.iov_len;
  return 0;
}
static int resource_unmap(uint32_t res) {
  return backings[res].iov.iov_base ? 0 : sr.resource_unmap(res);
}
static void resource_unref(uint32_t res) {
  struct iovec v = backings[res].iov;
  if (v.iov_base) sr.resource_detach_iov(res, NULL, NULL);
  sr.resource_unref(res);
  if (v.iov_base) {
    munmap(v.iov_base, v.iov_len);
    backings[res] = (struct backing){0};
  }
}

void gpu_copy_box(const struct gpu_layout *l, const struct gpu_transfer *t, int write,
                  uint8_t *backing, uint8_t *image) {
  const struct gpu_box *b = &t->box;
  backing += gpu_box_offset(l, t);
  for (uint32_t y = 0; y < b->h; y++) {
    uint8_t *src = backing + y * l->stride;
    uint8_t *dst = image + ((b->y + y) * l->image.width + b->x) * l->bpp;
    memcpy(write ? dst : src, write ? src : dst, b->w * l->bpp);
  }
}

// gfxstream cf47bd2 indexes both iovs by the packed image coordinates,
// ignores offset and copies one span including the gaps between rows.
// Stage those cases and refresh the whole image before a partial update.
static int transfer(uint32_t ctx, uint32_t res, int write, const struct gpu_transfer *t) {
  struct backing *a = &backings[res];
  struct gpu_layout *l = &a->layout;
  struct gpu_box b = t->box;
  int partial = b.w != l->image.width || b.h != l->image.height;
  int stage = partial || t->offset || l->stride != l->image.width * l->bpp;
  struct iovec v = {NULL, l->image.width * l->bpp * l->image.height};
  if (stage && !(v.iov_base = malloc(v.iov_len))) return -1;
  int e = 0;
  if (!write || partial)
    e = sr.transfer_read_iov(res, ctx, t->level, t->stride, t->layer_stride, &b, t->offset, stage ? &v : NULL, stage);
  if (!e && stage) gpu_copy_box(l, t, write, a->iov.iov_base, v.iov_base);
  if (!e && write)
    e = sr.transfer_write_iov(res, ctx, t->level, t->stride, t->layer_stride, &b, t->offset, stage ? &v : NULL, stage);
  free(v.iov_base);
  return e;
}

static int create_fence(uint32_t ctx, uint32_t ring, int ringed, uint64_t id) {
  struct sr_fence f = {SR_FLAG_FENCE | (ringed ? SR_FLAG_FENCE_RING_IDX : 0), id, ctx, (uint8_t)ring};
  return sr.create_fence(&f);
}

int gpu_renderer_load(const char *dir, int verbose, gpu_done_fn done, struct gpu_renderer *out) {
  char p[1100];
  snprintf(p, sizeof p, "%s/libgfxstream_backend.dylib", dir);
  void *h = dlopen(p, RTLD_NOW | RTLD_LOCAL);
  if (!h) { fprintf(stderr, "[dockless gpu] %s\n", dlerror()); return 0; }
#define SYM(f) (*(void **)&sr.f = dlsym(h, "stream_renderer_" #f))
  if (!(SYM(init) && SYM(get_cap_set) && SYM(fill_caps) && SYM(context_create) && SYM(context_destroy) &&
        SYM(ctx_attach_resource) && SYM(ctx_detach_resource) && SYM(submit_cmd) && SYM(create_blob) && SYM(resource_map) &&
        SYM(resource_create) && SYM(resource_attach_iov) && SYM(resource_detach_iov) &&
        SYM(transfer_read_iov) && SYM(transfer_write_iov) &&
        SYM(resource_unmap) && SYM(resource_unref) && SYM(create_fence))) return 0;
#undef SYM
  snprintf(p, sizeof p, "%s/libvulkan_kosmickrisp.dylib", dir);
  setenv("ANDROID_EMU_VK_ICD", "kosmickrisp", 1);
  setenv("ANDROID_EMU_VK_LOADER_PATH", p, 1);
  static char features[] = "VulkanBatchedDescriptorSetUpdate:disabled";
  struct sr_param prm[] = {
    {SR_PARAM_USER_DATA, 0}, {SR_PARAM_RENDERER_FLAGS, SR_FLAGS_USE_VK},
    {SR_PARAM_FENCE_CALLBACK, (uint64_t)(uintptr_t)fence_cb}, {SR_PARAM_DEBUG_CALLBACK, (uint64_t)(uintptr_t)debug_cb},
    {SR_PARAM_RENDERER_FEATURES, (uint64_t)(uintptr_t)features}};
  fence_done = done;
  debug_log = verbose;
  if (sr.init(prm, sizeof prm / sizeof *prm)) {
    fprintf(stderr, "[dockless gpu] gfxstream did not start\n");
    return 0;
  }
  *out = (struct gpu_renderer){
    .get_cap_set = sr.get_cap_set, .fill_caps = sr.fill_caps, .context_create = sr.context_create,
    .context_destroy = sr.context_destroy, .ctx_attach_resource = attach, .ctx_detach_resource = detach, .submit_cmd = submit,
    .create_blob = create_blob, .resource_map = resource_map, .resource_unmap = resource_unmap,
    .resource_create = resource_create, .transfer = transfer,
    .resource_unref = resource_unref, .create_fence = create_fence};
  return 1;
}
