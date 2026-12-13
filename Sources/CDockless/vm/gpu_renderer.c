// gfxstream's renderer on KosmicKrisp, loaded from $DOCKLESS_GPU.
#include "gpu.h"
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/uio.h>

// virtio-gpu-gfxstream-renderer.h
struct sr_param { uint64_t key, value; };
struct sr_fence { uint32_t flags; uint64_t fence_id; uint32_t ctx_id; uint8_t ring_idx; };
struct sr_debug { uint32_t debug_type; const char *message; };
struct sr_command { uint32_t ctx_id, cmd_size; uint8_t *cmd; uint32_t num_in_fences; void *fences; };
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
static void debug_cb(void *u, struct sr_debug *d) { (void)u; if (debug_log || d->debug_type <= 2) fprintf(stderr, "[dockless gpu] %s\n", d->message); }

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
    .create_blob = create_blob, .resource_map = sr.resource_map, .resource_unmap = sr.resource_unmap,
    .resource_unref = sr.resource_unref, .create_fence = create_fence};
  return 1;
}
