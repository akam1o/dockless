// Test SPI: a renderer with host-backed blobs and manually signalled fences.
#include "vm.h"
#include "gpu.h"
#include <dockless_testing.h>

struct fake_fence { uint32_t ctx, ring; int ringed; uint64_t id; };
static struct {
  int calls[DKL_GPU_NOPS], fail[DKL_GPU_NOPS], contexts, resources;
  struct { void *base; uint64_t size; } blob[MAXRES];
  struct fake_fence *fences;
  size_t nfences, cap;
} fake;

static int fake_call(enum dkl_test_gpu_op op) {
  fake.calls[op]++;
  if (fake.fail[op] < 0) { fake.fail[op]++; return 1; }
  return fake.fail[op] > 0 && --fake.fail[op] == 0;
}
int dkl_test_gpu_calls(enum dkl_test_gpu_op op) { return fake.calls[op]; }
void dkl_test_gpu_fail(enum dkl_test_gpu_op op, int nth) { fake.fail[op] = nth; }
int dkl_test_gpu_contexts(void) { return fake.contexts; }
int dkl_test_gpu_fences(void) { return sync_file_reap(); }
int dkl_test_gpu_empty_sync_file(proc_t *p) {
  pthread_mutex_lock(&proc_lock);
  int fd = sync_file_create(p, NULL, 0, NULL, 0);
  pthread_mutex_unlock(&proc_lock);
  return fd;
}
int dkl_test_gpu_resources(void) { return fake.resources; }
uint8_t *dkl_test_gpu_buffer(uint32_t r) { return r < MAXRES ? fake.blob[r].base : NULL; }

static void fake_cap_set(uint32_t id, uint32_t *version, uint32_t *size) {
  *version = fake_call(DKL_GPU_GET_CAP_SET) ? 0 : 1;
  *size = 4;
}
static void fake_caps(uint32_t id, uint32_t version, void *buf) {
  if (!fake_call(DKL_GPU_FILL_CAPS)) memcpy(buf, "test", 4);
}
static int fake_create(uint32_t ctx, uint32_t len, const char *name, uint32_t capset) {
  if (fake_call(DKL_GPU_CONTEXT_CREATE)) return -1;
  fake.contexts++;
  return 0;
}
static void fake_destroy(uint32_t ctx) { if (!fake_call(DKL_GPU_CONTEXT_DESTROY)) fake.contexts--; }
static void fake_attach(uint32_t ctx, uint32_t r) { fake_call(DKL_GPU_ATTACH); }
static void fake_detach(uint32_t ctx, uint32_t r) { fake_call(DKL_GPU_DETACH); }
static int fake_submit(uint32_t ctx, const void *cmd, uint32_t size) { return fake_call(DKL_GPU_SUBMIT); }
static int fake_blob(uint32_t ctx, uint32_t r, uint32_t mem, uint32_t flags, uint64_t id, uint64_t size) {
  if (fake_call(DKL_GPU_CREATE_BLOB)) return -1;
  fake.blob[r].size = size;
  fake.resources++;
  return 0;
}
static int fake_map(uint32_t r, void **addr, uint64_t *size) {
  if (fake_call(DKL_GPU_MAP)) return -1;
  *size = fake.blob[r].size;
  if (!fake.blob[r].base) {
    void *p = mmap(NULL, *size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANON, -1, 0);
    if (p == MAP_FAILED) return -1;
    fake.blob[r].base = p;
  }
  *addr = fake.blob[r].base;
  return 0;
}
static int fake_unmap(uint32_t r) { return fake_call(DKL_GPU_UNMAP); }
static void fake_unref(uint32_t r) {
  if (fake_call(DKL_GPU_UNREF)) return;
  if (fake.blob[r].base) munmap(fake.blob[r].base, fake.blob[r].size);
  fake.blob[r].base = NULL;
  fake.resources--;
}
static int fake_fence(uint32_t ctx, uint32_t ring, int ringed, uint64_t id) {
  if (fake_call(DKL_GPU_CREATE_FENCE)) return -1;
  if (fake.nfences == fake.cap) {
    size_t n = fake.cap ? 2 * fake.cap : 16;
    struct fake_fence *more = realloc(fake.fences, n * sizeof *more);
    if (!more) return -1;
    fake.fences = more; fake.cap = n;
  }
  fake.fences[fake.nfences++] = (struct fake_fence){ctx, ring, ringed, id};
  return 0;
}
int dkl_test_gpu_signal(uint64_t id) {
  for (size_t i = 0; i < fake.nfences; i++) if (fake.fences[i].id == id) {
    struct fake_fence f = fake.fences[i];
    fake.fences[i] = fake.fences[--fake.nfences];
    gpu_fence_done(f.ctx, f.ring, f.ringed, f.id);
    return 1;
  }
  return 0;
}
static int fake_vm_unmap(uint64_t ipa, uint64_t len) { return fake_call(DKL_GPU_VM_UNMAP); }
static int fake_vm_map(void *host, uint64_t ipa, uint64_t len, int exec) { return fake_call(DKL_GPU_VM_MAP); }
static int fake_remap(void *host, void *src) { return fake_call(DKL_GPU_REMAP) || host_remap(host, src, CH); }
static uint64_t fake_chunk(void) { return fake_call(DKL_GPU_CHUNK) ? 0 : chunk_try_alloc(); }

int dkl_test_gpu_install(int on) {
  if (on) {
    const char *priv = sys_private_dir();
    if (!priv || !gpu_make_tree(priv, 0)) return -1;
    static const struct gpu_renderer renderer = {
      .get_cap_set = fake_cap_set, .fill_caps = fake_caps, .context_create = fake_create,
      .context_destroy = fake_destroy, .ctx_attach_resource = fake_attach, .ctx_detach_resource = fake_detach, .submit_cmd = fake_submit,
      .create_blob = fake_blob, .resource_map = fake_map, .resource_unmap = fake_unmap,
      .resource_unref = fake_unref, .create_fence = fake_fence};
    gpu_vm_unmap = fake_vm_unmap;
    gpu_vm_map = fake_vm_map;
    gpu_remap = fake_remap;
    gpu_chunk = fake_chunk;
    gpu_install(&renderer);
  } else gpu_install(NULL);
  return 0;
}
void dkl_test_gpu_reset(void) {
  gpu_reset();
  for (int i = 1; i < MAXRES; i++) if (fake.blob[i].base) munmap(fake.blob[i].base, fake.blob[i].size);
  free(fake.fences);
  memset(&fake, 0, sizeof fake);
  gpu_node_reset();
}
