// Test SPI: a renderer with host-backed blobs and manually signalled fences.
#include "vm.h"
#include "gpu_link.h"
#include <sys/socket.h>
#include <dockless_testing.h>

struct fake_fence { uint32_t ctx, ring; int ringed; uint64_t id; };
static struct {
  _Atomic int contexts, resources;
  int calls[DKL_GPU_NOPS], fail[DKL_GPU_NOPS], block[DKL_GPU_NOPS], blocked;
  struct { void *base; uint64_t size; } blob[MAXRES];
  struct { struct gpu_layout layout; uint8_t *pixels; } image[MAXRES];
  struct fake_fence *fences;
  size_t nfences, cap;
} fake;

static struct {
  int fd;
  pthread_t thread;
  mach_port_t port;
  struct gpu_renderer renderer;
} server = {.fd = -1};

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t changed = PTHREAD_COND_INITIALIZER;

static int fake_call(enum dkl_test_gpu_op op) {
  pthread_mutex_lock(&lock);
  fake.calls[op]++;
  if (fake.block[op] && !--fake.block[op]) {
    fake.blocked = 1;
    pthread_cond_broadcast(&changed);
    // Bound a regression that strands the test thread inside close or ioctl.
    struct timespec timeout = {10, 0};
    while (fake.blocked && !pthread_cond_timedwait_relative_np(&changed, &lock, &timeout)) {}
    fake.blocked = 0;
  }
  int fail = fake.fail[op] < 0 || (fake.fail[op] && !--fake.fail[op]);
  if (fake.fail[op] < 0) fake.fail[op]++;
  pthread_mutex_unlock(&lock);
  return fail;
}
int dkl_test_gpu_calls(enum dkl_test_gpu_op op) {
  pthread_mutex_lock(&lock);
  int n = fake.calls[op];
  pthread_mutex_unlock(&lock);
  return n;
}
void dkl_test_gpu_fail(enum dkl_test_gpu_op op, int nth) {
  pthread_mutex_lock(&lock);
  fake.fail[op] = nth;
  pthread_mutex_unlock(&lock);
}
void dkl_test_gpu_block(enum dkl_test_gpu_op op, int nth) {
  pthread_mutex_lock(&lock);
  fake.block[op] = nth;
  pthread_mutex_unlock(&lock);
}
int dkl_test_gpu_blocked(void) {
  pthread_mutex_lock(&lock);
  struct timespec timeout = {2, 0};
  while (!fake.blocked && !pthread_cond_timedwait_relative_np(&changed, &lock, &timeout)) {}
  int blocked = fake.blocked;
  pthread_mutex_unlock(&lock);
  return blocked;
}
void dkl_test_gpu_unblock(void) {
  pthread_mutex_lock(&lock);
  fake.blocked = 0;
  memset(fake.block, 0, sizeof fake.block);
  pthread_cond_broadcast(&changed);
  pthread_mutex_unlock(&lock);
}
void dkl_test_gpu_drain(void) { gpu_drain(); }
int dkl_test_gpu_slot(proc_t *p, int fd) {
  pthread_mutex_lock(&proc_lock);
  pthread_mutex_lock(&gpu_lock);
  int k = gfd_of(fd_host(p, fd));
  pthread_mutex_unlock(&gpu_lock);
  pthread_mutex_unlock(&proc_lock);
  return k;
}
int dkl_test_gpu_contexts(void) { return fake.contexts; }
int dkl_test_gpu_fences(void) { return sync_file_reap(); }
int dkl_test_gpu_empty_sync_file(proc_t *p) {
  pthread_mutex_lock(&proc_lock);
  int fd = sync_file_create(p, NULL, 0, NULL, 0);
  pthread_mutex_unlock(&proc_lock);
  return fd;
}
int dkl_test_gpu_resources(void) { return fake.resources; }
uint8_t *dkl_test_gpu_image(uint32_t r) { return r < MAXRES ? fake.image[r].pixels : NULL; }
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
static int fake_resource_create(uint32_t r, const struct gpu_layout *l) {
  if (fake_call(DKL_GPU_RESOURCE_CREATE)) return -1;
  void *p = mmap(NULL, l->size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANON, -1, 0);
  if (p == MAP_FAILED) return -1;
  fake.image[r].pixels = calloc(l->image.height, l->image.width * l->bpp);
  if (!fake.image[r].pixels) { munmap(p, l->size); return -1; }
  fake.image[r].layout = *l;
  fake.blob[r].base = p;
  fake.blob[r].size = l->size;
  fake.resources++;
  return 0;
}
static int fake_transfer(uint32_t ctx, uint32_t r, int write, const struct gpu_transfer *t) {
  if (fake_call(DKL_GPU_TRANSFER)) return -1;
  gpu_copy_box(&fake.image[r].layout, t, write, fake.blob[r].base, fake.image[r].pixels);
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
  free(fake.image[r].pixels);
  fake.image[r].pixels = NULL;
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
    (server.fd >= 0 ? gpu_server_done : gpu_fence_done)(f.ctx, f.ring, f.ringed, f.id);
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
      .resource_create = fake_resource_create, .transfer = fake_transfer,
      .resource_unref = fake_unref, .create_fence = fake_fence};
    gpu_vm_unmap = fake_vm_unmap;
    gpu_vm_map = fake_vm_map;
    gpu_remap = fake_remap;
    gpu_chunk = fake_chunk;
    return gpu_install(&renderer);
  } else gpu_install(NULL);
  return 0;
}
static void *serve_fake(void *arg) {
  gpu_server(server.fd, server.port, &server.renderer);
  shutdown(server.fd, SHUT_RDWR);
  return NULL;
}
int dkl_test_gpu_remote(void) {
  int pair[2];
  if (dkl_test_gpu_install(1) || socketpair(AF_UNIX, SOCK_STREAM, 0, pair)) return -1;
  server.renderer = gpu.renderer;
  server.fd = pair[1];
  if (mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &server.port) ||
      mach_port_insert_right(mach_task_self(), server.port, server.port, MACH_MSG_TYPE_MAKE_SEND) ||
      pthread_create(&server.thread, NULL, serve_fake, NULL)) {
    if (server.port) mach_port_mod_refs(mach_task_self(), server.port, MACH_PORT_RIGHT_RECEIVE, -1);
    close(pair[0]);
    close(server.fd);
    server.fd = -1;
    return -1;
  }
  return gpu_remote_start(pair[0], server.port, 0, 1000) && gpu_remote_renderer(&gpu.renderer) ? 0 : -1;
}
void dkl_test_gpu_disconnect(void) {
  shutdown(server.fd, SHUT_RDWR);
}
void dkl_test_gpu_reset(void) {
  dkl_test_gpu_unblock();
  if (server.fd >= 0) {
    gpu_drain();
    gpu_remote_reset();
    pthread_join(server.thread, NULL);
    close(server.fd);
    mach_port_deallocate(mach_task_self(), server.port);
    server.fd = -1;
  }
  gpu_reset();
  for (int i = 1; i < MAXRES; i++) {
    if (fake.blob[i].base) munmap(fake.blob[i].base, fake.blob[i].size);
    free(fake.image[i].pixels);
  }
  free(fake.fences);
  memset(&fake, 0, sizeof fake);
  gpu_node_reset();
}
