// The virtio-gpu render node, its contexts and blob mappings (docs/gpu.md).
#include "vm.h"
#include "gpu.h"

struct gpu_device gpu = {.res_next = 1};
// mmap and close come in with the mm lock or proc_lock held. Neither may be taken under gpu_lock.
pthread_mutex_t gpu_lock = PTHREAD_MUTEX_INITIALIZER;
static int gpu_state;  // 0 not looked at, 1 on, -1 off
int gpu_state_load(void) { return __atomic_load_n(&gpu_state, __ATOMIC_ACQUIRE); }

// an open node: its host fd (a pipe's read end: never readable, no events are asked for) and its context
static struct gpufd { int h, wfd, ctx; dev_t dev; ino_t ino; } gfds[MAXGPUFD];
static uint8_t gpu_acc[MAXHOSTFD];  // access mode + 1: gpu_getfl runs under sobj_lock, cannot take gpu_lock
static int ctx_next = 1;

// First lookup with $DOCKLESS_GPU set starts the renderer and publishes the tree.
int gpu_on(void) {
  int s = gpu_state_load();
  if (s) return s > 0;
  pthread_mutex_lock(&gpu_lock);
  s = gpu_state_load();
  if (s) { pthread_mutex_unlock(&gpu_lock); return s > 0; }
  int ok = 0;
  const char *lib = getenv("DOCKLESS_GPU"), *priv = sys_private_dir();
  if (lib && *lib && priv) {
    gpu.trace = getenv("DOCKLESS_GPU_TRACE") != NULL;
    ok = gpu_renderer_load(lib, vm_log, gpu_fence_done, &gpu.renderer);
  }
  if (ok) ok = gpu_make_tree(priv, 1);
  __atomic_store_n(&gpu_state, ok ? 1 : -1, __ATOMIC_RELEASE);
  pthread_mutex_unlock(&gpu_lock);
  return ok;
}

int gpu_is_pipe(dev_t dev, ino_t ino) {
  pthread_mutex_lock(&gpu_lock);
  int k;
  for (k = 0; k < MAXGPUFD; k++) if (gfds[k].h > 0 && gfds[k].dev == dev && gfds[k].ino == ino) break;
  pthread_mutex_unlock(&gpu_lock);
  return k < MAXGPUFD;
}
int gpu_open(int flags) {
  if ((flags & 0300) == 0300) return -17;  // O_CREAT | O_EXCL
  if (flags & 040000) return -20;  // O_DIRECTORY
  int pp[2];
  struct stat st;
  int e = sys_pipe_obj(pp, flags, &st);
  if (e) return e;
  pthread_mutex_lock(&gpu_lock);
  int k;
  for (k = 0; k < MAXGPUFD && gfds[k].h > 0; k++) {}
  if (k == MAXGPUFD) { pthread_mutex_unlock(&gpu_lock); close(pp[0]); close(pp[1]); return -24; }
  gfds[k].h = pp[0]; gfds[k].wfd = pp[1]; gfds[k].ctx = 0;
  if (pp[0] < MAXHOSTFD) __atomic_store_n(&gpu_acc[pp[0]], (flags & O_ACCMODE) + 1, __ATOMIC_RELAXED);
  gfds[k].dev = st.st_dev; gfds[k].ino = st.st_ino;
  pthread_mutex_unlock(&gpu_lock);
  return pp[0];
}
int gfd_of(int h) {
  for (int k = 0; k < MAXGPUFD; k++) if (gfds[k].h == h) return k;
  return -1;
}
int gpu_context(int slot) { return gfds[slot].ctx; }
int gpu_context_create(int slot, const char *name, uint32_t capset) {
  int id = ctx_next++;
  if (gpu.renderer.context_create((uint32_t)id, (uint32_t)strlen(name), name, capset)) return -EINVAL;
  gfds[slot].ctx = id;
  return 0;
}
// F_GETFL: the pipe itself is always read-only.
int gpu_getfl(int h, int fl) {
  if (fl < 0 || (unsigned)h >= MAXHOSTFD) return fl;
  int acc = __atomic_load_n(&gpu_acc[h], __ATOMIC_RELAXED);
  return acc ? (fl & ~O_ACCMODE) | (acc - 1) : fl;
}

int gem_live(int h, uint64_t r) {
  return r && r < MAXRES && gpu.res[r].used && gpu.res[r].owner == h && gpu.res[r].gem;
}

// gpu_lock and fence_lock held. Keep every unfinished timeline.
void res_prune(struct res *r) {
  for (int i = r->nbusy - 1; i >= 0; i--) {
    struct point f = r->busy[i];
    if (point_done(f)) r->busy[i] = r->busy[--r->nbusy];
  }
}
static int pending;
// the blob's chunks back to ordinary memory, and the blob to the renderer once nothing holds it
void res_drop(int r) {
  if (!gpu.res[r].used || gpu.res[r].gem || gpu.res[r].obj) return;
  if (gpu.res[r].nbusy) {
    pthread_mutex_lock(&fence_lock);
    res_prune(&gpu.res[r]);
    pthread_mutex_unlock(&fence_lock);
    if (gpu.res[r].nbusy) { gpu.res[r].next = pending; pending = r; return; }
  }
  if (gpu.res[r].mapped) gpu.renderer.resource_unmap((uint32_t)r);
  gpu.renderer.resource_unref((uint32_t)r);
  free(gpu.res[r].busy);
  memset(&gpu.res[r], 0, sizeof gpu.res[r]);
}
// Retry on the guest thread. The renderer may call gpu_fence_done inside a renderer call.
void res_reap(void) {
  int r = pending;
  pending = 0;
  while (r) {
    int next = gpu.res[r].next;
    res_drop(r);
    r = next;
  }
}
static int blob_remap(void *host, void *src) { return host_remap(host, src, CH); }
int (*gpu_vm_unmap)(uint64_t, uint64_t) = vcpu_vm_unmap;
int (*gpu_vm_map)(void *, uint64_t, uint64_t, int) = vcpu_vm_map;
int (*gpu_remap)(void *, void *) = blob_remap;
uint64_t (*gpu_chunk)(void) = chunk_try_alloc;

// An incomplete conversion is already unmapped. Never recycle a chunk unless ordinary RAM is back.
static void blob_restore(uint64_t pa, int mapped) {
  void *hp = pa_host(pa);
  if ((mapped && gpu_vm_unmap(pa, CH)) ||
      mmap(hp, CH, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANON | MAP_FIXED, -1, 0) == MAP_FAILED ||
      gpu_vm_map(hp, pa, CH, 1)) {
    fprintf(stderr, "[dockless gpu] chunk %#llx left out of guest memory\n", (unsigned long long)pa);
    return;
  }
  chunk_put(pa);
}
static void blob_restore_chunks(sobj_t *o) {
  for (size_t k = 0; k < o->nchunks; k++) blob_restore(o->chunks[k], 1);
}
static void blob_release(sobj_t *o) {
  blob_restore_chunks(o);
  pthread_mutex_lock(&gpu_lock);
  for (int r = 1; r < MAXRES; r++) if (gpu.res[r].obj == o) { gpu.res[r].obj = NULL; res_drop(r); }
  pthread_mutex_unlock(&gpu_lock);
}
// (gpu_lock held) the blob's memory as chunks of guest RAM, made at its first mmap
static sobj_t *blob_obj(int r) {
  if (gpu.res[r].obj && sobj_tryget(gpu.res[r].obj)) return gpu.res[r].obj;
  void *hva = gpu.res[r].mapped;
  sobj_t *o = NULL;
  if (!hva) {
    uint64_t size = 0;
    if (gpu.renderer.resource_map((uint32_t)r, &hva, &size)) return NULL;
    if (!hva || size < gpu.res[r].size) goto fail;
    if ((uintptr_t)hva & (CH - 1)) {
      fprintf(stderr, "[dockless gpu] blob %d at %p: not on a 16 KB page\n", r, hva);
      goto fail;
    }
  }
  size_t n = (gpu.res[r].size + CH - 1) / CH;
  o = sobj_try_anon();
  if (!o) goto fail;
  o->chunks = calloc(n, sizeof *o->chunks);
  if (!o->chunks) goto fail;
  o->release = blob_restore_chunks;  // rollback via sobj_put must not take gpu_lock again
  for (size_t k = 0; k < n; k++) {
    uint64_t pa = gpu_chunk();
    if (!pa) goto fail;
    if (gpu_vm_unmap(pa, CH)) { chunk_put(pa); goto fail; }  // still ordinary RAM
    void *hp = pa_host(pa);
    if (gpu_remap(hp, (uint8_t *)hva + k * CH) || gpu_vm_map(hp, pa, CH, 0)) {
      blob_restore(pa, 0);
      goto fail;
    }
    o->chunks[o->nchunks++] = pa;
  }
  o->release = blob_release;
  gpu.res[r].mapped = hva;
  gpu.res[r].obj = o;
  return o;
fail:
  sobj_put(o);
  if (!gpu.res[r].mapped) gpu.renderer.resource_unmap((uint32_t)r);
  return NULL;
}
// vm_mmap: the node mapped at MAP's offset (resource << 32): the blob's object, and its offset in it
int gpu_mmap_obj(int h, uint64_t addr, uint64_t len, uint64_t *off, sobj_t **obj) {
  if (gpu_state_load() <= 0) return 0;
  pthread_mutex_lock(&gpu_lock);
  int e = 0;
  if (gfd_of(h) >= 0) {
    uint64_t r = *off >> 32, at = *off & 0xffffffffull;
    if (!obj || ((addr | at) & (CH - 1)) || !gem_live(h, r) ||
        at >= gpu.res[r].size || len > PG_ROUND(gpu.res[r].size) - at) e = -EINVAL;
    else if (!(*obj = blob_obj((int)r))) e = -ENOMEM;
    else *off = at;
  }
  pthread_mutex_unlock(&gpu_lock);
  return e;
}

// href_put: a node's last descriptor closed: its context and the blobs it still holds go
void gpu_closed(int h) {
  if (gpu_state_load() <= 0) return;
  pthread_mutex_lock(&gpu_lock);
  int k = gfd_of(h);
  if (k >= 0) {
    if ((unsigned)h < MAXHOSTFD) __atomic_store_n(&gpu_acc[h], 0, __ATOMIC_RELAXED);
    uint32_t ctx = (uint32_t)gfds[k].ctx;
    if (ctx) {
      gpu.renderer.context_destroy(ctx);
      fence_retire(k, ctx);
    }
    res_reap();
    for (int r = 1; r < MAXRES; r++) if (gem_live(h, r)) { gpu.res[r].gem = 0; res_drop(r); }
    close(gfds[k].wfd);
    memset(&gfds[k], 0, sizeof gfds[k]);
  }
  pthread_mutex_unlock(&gpu_lock);
  sync_file_close(h);
}

// Leave this timeline last. Keep its old id until submit succeeds.
int res_prepare(struct res *r, uint32_t ctx, uint32_t ring) {
  struct point f = {ctx, ring, 0, -1};
  for (int i = 0; i < r->nbusy; i++) if (r->busy[i].ctx == ctx && r->busy[i].ring == ring) {
    f = r->busy[i];
    r->busy[i] = r->busy[--r->nbusy];
    break;
  }
  if (r->nbusy == r->cap) res_prune(r);
  if (r->nbusy == r->cap) {
    int n = r->cap ? 2 * r->cap : 4;
    struct point *more = realloc(r->busy, n * sizeof *more);
    if (!more) return -1;
    r->busy = more; r->cap = n;
  }
  r->busy[r->nbusy++] = f;
  return 0;
}

// Test SPI: engine tests run one at a time.
void gpu_install(const struct gpu_renderer *r) {
  if (r) gpu.renderer = *r;
  gpu.trace = r && getenv("DOCKLESS_GPU_TRACE") != NULL;
  __atomic_store_n(&gpu_state, r ? 1 : -1, __ATOMIC_RELEASE);
}
void gpu_reset(void) {
  __atomic_store_n(&gpu_state, 0, __ATOMIC_RELEASE);
  gpu_vm_unmap = vcpu_vm_unmap;
  gpu_vm_map = vcpu_vm_map;
  gpu_remap = blob_remap;
  gpu_chunk = chunk_try_alloc;
  gpu.renderer = (struct gpu_renderer){0};
  for (int i = 0; i < MAXGPUFD; i++) if (gfds[i].h) close(gfds[i].wfd);
  memset(gfds, 0, sizeof gfds);
  memset(gpu_acc, 0, sizeof gpu_acc);
  gpu_fence_reset();
  gpu_ioctl_reset();
  gpu.trace = 0;
  for (int i = 1; i < MAXRES; i++) free(gpu.res[i].busy);
  memset(gpu.res, 0, sizeof gpu.res);
  pending = 0; ctx_next = 1; gpu.res_next = 1;
}
