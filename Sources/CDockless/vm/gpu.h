// The render node's renderer and private VM hooks.
#pragma once
#include <pthread.h>
#include <stdint.h>
#include <sys/types.h>

// Commands and names are host copies. A mapped blob stays valid until resource_unmap.
struct gpu_renderer {
  void (*get_cap_set)(uint32_t id, uint32_t *max_version, uint32_t *size);
  void (*fill_caps)(uint32_t id, uint32_t version, void *buf);
  int (*context_create)(uint32_t ctx, uint32_t name_len, const char *name, uint32_t capset);
  void (*context_destroy)(uint32_t ctx);
  void (*ctx_detach_resource)(uint32_t ctx, uint32_t res);
  int (*submit_cmd)(uint32_t ctx, const void *cmd, uint32_t size);
  int (*create_blob)(uint32_t ctx, uint32_t res, uint32_t mem, uint32_t flags, uint64_t blob_id, uint64_t size);
  int (*resource_map)(uint32_t res, void **hva, uint64_t *size);
  int (*resource_unmap)(uint32_t res);
  void (*resource_unref)(uint32_t res);
  int (*create_fence)(uint32_t ctx, uint32_t ring, int ringed, uint64_t id);
};
// Completion can be synchronous. Unringed fences share one global timeline.
typedef void (*gpu_done_fn)(uint32_t ctx, uint32_t ring, int ringed, uint64_t id);
int gpu_renderer_load(const char *dir, int verbose, gpu_done_fn done, struct gpu_renderer *out);

#define MAXRES 4096
void gpu_fence_done(uint32_t ctx, uint32_t ring, int ringed, uint64_t id);
int gpu_make_tree(const char *priv, int cleanup);
int gpu_on(void);
int gpu_state_load(void);
int gpu_is_pipe(dev_t dev, ino_t ino);

#define MAXGPUFD 1024
struct point { uint32_t ctx, ring; uint64_t id; int slot; };  // slot only for unfenced global work, else -1
// a resource (a blob): who made it, its size, its chunks once mapped
struct res {
  int used, owner, gem;
  void *mapped;  // renderer mapping held until res_drop, across guest munmaps
  uint64_t size, serial;
  struct sobj *obj;
  struct point *busy;  // latest fence on each timeline
  int nbusy, cap, next;
};

// Lock order: proc_lock, mm, gpu_lock, fence_lock. Renderer callbacks take only fence_lock.
extern pthread_mutex_t gpu_lock, fence_lock;
extern struct gpu_device {
  struct gpu_renderer renderer;
  int trace;
  struct res res[MAXRES];
  uint64_t res_next;
} gpu;

int gfd_of(int h);
int gpu_context(int slot);
int gpu_context_create(int slot, const char *name, uint32_t capset);
int gem_live(int h, uint64_t r);
void res_drop(int r);
void res_reap(void);
void res_prune(struct res *r);
int res_prepare(struct res *r, uint32_t ctx, uint32_t ring);

struct gpu_request {
  struct vtask *t;
  struct proc *p;
  struct mm *m;
  int h, slot, ctx;  // pinned node or sync-file slot
  uint64_t arg;
  size_t out;
  int skip_out;
  _Alignas(uint64_t) uint8_t a[128];
};
int sync_file_info(struct gpu_request *q);
int sync_file_slot(int h);
void sync_file_close(int h);
int sync_file_wait(struct vtask *t, int fd);
void fence_retire(int slot, uint32_t ctx);
int fence_wait(struct vtask *t, struct point p);
void fence_cancel(void);
void fence_set_slot(int h, int slot);
// fence_lock held
int point_done(struct point p);
int fence_reserve(struct point *p, int sync, int wfd, int *added);

// Test SPI
void gpu_fence_reset(void);
void gpu_ioctl_reset(void);
extern int (*gpu_vm_unmap)(uint64_t, uint64_t);
extern int (*gpu_vm_map)(void *, uint64_t, uint64_t, int);
extern int (*gpu_remap)(void *, void *);
extern uint64_t (*gpu_chunk)(void);
void gpu_install(const struct gpu_renderer *renderer);
void gpu_reset(void);
void gpu_node_reset(void);
