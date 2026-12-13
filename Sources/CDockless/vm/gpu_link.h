// Private protocol between two instances of the same executable. Native byte
// order, one call outstanding. Variable-length payloads follow the header.
// A zero reply sequence is a fence callback, possible even before FENCE returns.
#pragma once
#include "gpu.h"
#include <mach/mach.h>
#include <mach/mach_vm.h>

enum gpu_op {
  GPU_READY, GPU_CAP_SET, GPU_CAPS, GPU_CREATE, GPU_DESTROY, GPU_ATTACH, GPU_DETACH,
  GPU_SUBMIT, GPU_BLOB, GPU_MAP, GPU_UNMAP, GPU_UNREF, GPU_FENCE, GPU_RESOURCE, GPU_TRANSFER
};
struct gpu_call {
  uint32_t op, seq, ctx, res, arg, flags;
  uint64_t id, size;
};
struct gpu_reply {
  uint32_t seq;
  int32_t result;
  uint32_t ctx, ring, ringed, version;
  uint64_t id, size;  // CAP_SET and MAP sizes, or bytes following CAPS
};
#define GPU_CAP_LIMIT (1u << 20)
#define GPU_SOCKET 3

int gpu_read_all(int fd, void *data, size_t n);
int gpu_send_port(mach_port_t dest, mach_port_t port, int make, uint32_t seq);
mach_port_t gpu_receive_port(mach_port_t port, uint32_t seq, pid_t sender);
void gpu_server(int fd, mach_port_t dest, const struct gpu_renderer *r);
void gpu_server_done(uint32_t ctx, uint32_t ring, int ringed, uint64_t id);
int gpu_remote_start(int fd, mach_port_t port, pid_t pid, uint32_t timeout_ms);
void gpu_remote_reset(void);
