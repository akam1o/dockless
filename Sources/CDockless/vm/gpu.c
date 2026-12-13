// The virtio-gpu render node, its contexts and blob mappings (docs/gpu.md).
#include "vm.h"
#include "gpu.h"

struct gpu_device gpu = {.res_next = 1};
// mmap and close come in with the mm lock or proc_lock held. Neither may be taken under gpu_lock.
pthread_mutex_t gpu_lock = PTHREAD_MUTEX_INITIALIZER;
static int gpu_state;  // 0 not looked at, 1 on, -1 off
int gpu_state_load(void) { return __atomic_load_n(&gpu_state, __ATOMIC_ACQUIRE); }

// an open node: its host fd (a pipe's read end: never readable, no events are asked for) and its context
#define MAXGEM 4095
static struct gpufd {
  int h, wfd, ctx;
  dev_t dev;
  ino_t ino;
} gfds[MAXGPUFD];
// Keep the frequently scanned fd table compact. Handle and resource zero are invalid.
static uint16_t gems[MAXGPUFD][MAXGEM + 1];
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
  for (int i = 1; i <= MAXGEM; i++) if (gems[slot][i])
    gpu.renderer.ctx_attach_resource(id, gems[slot][i]);
  return 0;
}
// F_GETFL: the pipe itself is always read-only.
int gpu_getfl(int h, int fl) {
  if (fl < 0 || (unsigned)h >= MAXHOSTFD) return fl;
  int acc = __atomic_load_n(&gpu_acc[h], __ATOMIC_RELAXED);
  int r = dma_resource(h);
  if (r) acc = gpu.res[r].dma.access;
  return acc ? (fl & ~O_ACCMODE) | (acc - 1) : fl;
}

int gem_resource(int slot, uint32_t handle) {
  return handle <= MAXGEM ? gems[slot][handle] : 0;
}

// One handle per resource per open. create_blob already attached the creator.
int gem_install(int slot, int r, int imported) {
  struct gpufd *g = &gfds[slot];
  int hd = 0;
  for (int i = 1; i <= MAXGEM; i++) {
    if (gems[slot][i] == r) return i;
    if (!gems[slot][i] && !hd) {
      hd = i;
      if (!imported) break;
    }
  }
  if (!hd) return -ENOMEM;
  gems[slot][hd] = r;
  gpu.res[r].handles++;
  if (imported && g->ctx) gpu.renderer.ctx_attach_resource(g->ctx, r);
  return hd;
}

int gem_close(int slot, uint32_t handle) {
  int r = gem_resource(slot, handle);
  if (!r) return -EINVAL;
  gems[slot][handle] = 0;
  if (gfds[slot].ctx) gpu.renderer.ctx_detach_resource(gfds[slot].ctx, r);
  gpu.res[r].handles--;
  res_drop(r);
  return 0;
}

// gpu_lock and fence_lock held. Keep every unfinished timeline.
static void points_prune(struct point_set *set) {
  for (int i = set->n - 1; i >= 0; i--)
    if (point_done(set->points[i])) set->points[i] = set->points[--set->n];
}
void res_prune(struct res *r) {
  points_prune(&r->writers);
  points_prune(&r->readers);
}

// Reserve the entire import (or submission) before publishing any of it.
int points_reserve(struct point_set *set, int count) {
  if (set->n + count > set->cap) points_prune(set);
  if (set->n + count <= set->cap) return 0;
  int n = set->cap ? 2 * set->cap : 4;
  if (n < set->n + count) n = set->n + count;
  struct point *more = realloc(set->points, n * sizeof *more);
  if (!more) return -ENOMEM;
  set->points = more;
  set->cap = n;
  return 0;
}
void points_add(struct point_set *set, struct point f) {
  if (point_done(f)) return;
  for (int i = 0; i < set->n; i++) {
    struct point *old = &set->points[i];
    if (old->ctx != f.ctx || old->ring != f.ring || old->slot != f.slot) continue;  // a submitter slot retires on its own
    if (old->id < f.id || point_done(*old)) *old = f;
    return;
  }
  set->points[set->n++] = f;
}

static void res_free_points(struct res *r) {
  free(r->writers.points);
  free(r->readers.points);
}
static int pending;
// the blob's chunks back to ordinary memory, and the blob to the renderer once nothing holds it
void res_drop(int r) {
  if (!gpu.res[r].used || gpu.res[r].handles || gpu.res[r].dma.files || gpu.res[r].obj) return;
  if (gpu.res[r].writers.n || gpu.res[r].readers.n) {
    pthread_mutex_lock(&fence_lock);
    res_prune(&gpu.res[r]);
    pthread_mutex_unlock(&fence_lock);
    if (gpu.res[r].writers.n || gpu.res[r].readers.n) { gpu.res[r].next = pending; pending = r; return; }
  }
  if (gpu.res[r].mapped) gpu.renderer.resource_unmap((uint32_t)r);
  gpu.renderer.resource_unref((uint32_t)r);
  res_free_points(&gpu.res[r]);
  memset(&gpu.res[r], 0, sizeof gpu.res[r]);
}
// Retry on the guest thread. The renderer may call gpu_fence_done inside a renderer call.
void res_reap(void) {
  dma_reap();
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
// vm_mmap: node offsets encode the local handle in the high word. dma-buf offsets are plain bytes.
int gpu_mmap_obj(int h, uint64_t addr, uint64_t len, uint64_t *off, sobj_t **obj) {
  if (gpu_state_load() <= 0) return 0;
  pthread_mutex_lock(&gpu_lock);
  int e = 0;
  int slot = gfd_of(h);
  int r = slot >= 0 ? gem_resource(slot, *off >> 32) : dma_resource(h);
  if (slot >= 0 || r) {
    uint64_t at = slot >= 0 ? (uint32_t)*off : *off;
    if (!obj || ((addr | at) & (CH - 1)) || !r ||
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
    for (int i = 1; i <= MAXGEM; i++) if (gems[k][i]) gem_close(k, i);
    if (ctx) {
      gpu.renderer.context_destroy(ctx);
      fence_retire(k, ctx);
    }
    res_reap();
    syncobj_close(k);
    close(gfds[k].wfd);
    memset(&gfds[k], 0, sizeof gfds[k]);
  }
  pthread_mutex_unlock(&gpu_lock);
  sync_file_close(h);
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
  memset(gems, 0, sizeof gems);
  memset(gpu_acc, 0, sizeof gpu_acc);
  gpu_fence_reset();
  for (int i = 0; i < MAXGPUFD; i++) syncobj_close(i);
  gpu_ioctl_reset();
  gpu.trace = 0;
  for (int i = 1; i < MAXRES; i++) res_free_points(&gpu.res[i]);
  memset(gpu.res, 0, sizeof gpu.res);
  pending = 0; ctx_next = 1; gpu.res_next = 1;
}
