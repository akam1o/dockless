// dockless __gpu: the only process that loads gfxstream or uses Metal.
#include "gpu_link.h"
#include <dockless.h>
#include <errno.h>
#include <servers/bootstrap.h>
#include <signal.h>
#include <stdlib.h>
#include <sys/event.h>
#include <sys/socket.h>
#include <unistd.h>

int gpu_read_all(int fd, void *data, size_t n) {
  while (n) {
    ssize_t k = read(fd, data, n);
    if (k < 0 && errno == EINTR) continue;
    if (k <= 0) return 0;
    n -= k;
    data = (char *)data + k;
  }
  return 1;
}

// The bootstrap port is only for the hello. Exchange private send rights,
// then send each memory entry before its socket reply, with the same sequence.
struct port_message {
  mach_msg_header_t header;
  mach_msg_body_t body;
  mach_msg_port_descriptor_t right;
};

int gpu_send_port(mach_port_t dest, mach_port_t port, int make, uint32_t seq) {
  struct port_message m = {
    .header = {.msgh_bits = MACH_MSGH_BITS_COMPLEX | MACH_MSG_TYPE_COPY_SEND,
               .msgh_remote_port = dest, .msgh_size = sizeof m, .msgh_id = (int32_t)seq},
    .body.msgh_descriptor_count = 1,
    .right = {.name = port, .type = MACH_MSG_PORT_DESCRIPTOR,
              .disposition = make ? MACH_MSG_TYPE_MAKE_SEND : MACH_MSG_TYPE_COPY_SEND}
  };
  return mach_msg(&m.header, MACH_SEND_MSG | MACH_SEND_TIMEOUT, sizeof m, 0, 0, 1000, 0) == KERN_SUCCESS;
}

mach_port_t gpu_receive_port(mach_port_t port, uint32_t seq, pid_t sender) {
  struct { struct port_message m; mach_msg_audit_trailer_t trailer; } buf;
  struct port_message *m = &buf.m;
  int opts = MACH_RCV_MSG | MACH_RCV_TIMEOUT | MACH_RCV_TRAILER_ELEMENTS(MACH_RCV_TRAILER_AUDIT);
  if (mach_msg(&m->header, opts, 0, sizeof buf, port, seq ? 0 : 10000, 0)) return MACH_PORT_NULL;
  if (m->header.msgh_size != sizeof *m || !(m->header.msgh_bits & MACH_MSGH_BITS_COMPLEX) ||
      m->header.msgh_remote_port || (uint32_t)m->header.msgh_id != seq ||
      m->body.msgh_descriptor_count != 1 || m->right.type != MACH_MSG_PORT_DESCRIPTOR ||
      m->right.disposition != MACH_MSG_TYPE_PORT_SEND ||
      buf.trailer.msgh_audit.val[5] != (uint32_t)sender) {
    mach_msg_destroy(&m->header);
    return MACH_PORT_NULL;
  }
  return m->right.name;
}

static int output = GPU_SOCKET;
static pthread_mutex_t writer = PTHREAD_MUTEX_INITIALIZER;
static int send_all(const void *data, size_t n) {
  while (n) {
    ssize_t k = send(output, data, n, MSG_NOSIGNAL);
    if (k < 0 && errno == EINTR) continue;
    if (k <= 0) return 0;
    n -= k;
    data = (const char *)data + k;
  }
  return 1;
}
static int respond(struct gpu_reply reply, const void *payload) {
  pthread_mutex_lock(&writer);
  int ok = send_all(&reply, sizeof reply) && (!payload || send_all(payload, reply.size));
  if (!ok) shutdown(output, SHUT_RDWR);
  pthread_mutex_unlock(&writer);
  return ok;
}
void gpu_server_done(uint32_t ctx, uint32_t ring, int ringed, uint64_t id) {
  respond((struct gpu_reply){.ctx = ctx, .ring = ring, .ringed = ringed, .id = id}, NULL);
}

static int share(mach_port_t dest, uint32_t seq, void *p, uint64_t size) {
  if (!p || ((uintptr_t)p & vm_page_mask) || !size || size > (1ull << 32)) return 0;
  memory_object_size_t pages = round_page(size);
  mach_port_t entry;
  if (mach_make_memory_entry_64(mach_task_self(), &pages, (uintptr_t)p,
      VM_PROT_READ | VM_PROT_WRITE | MAP_MEM_VM_SHARE, &entry, 0)) return 0;
  int ok = pages >= size && gpu_send_port(dest, entry, 0, seq);
  mach_port_deallocate(mach_task_self(), entry);
  return ok;
}

void gpu_server(int fd, mach_port_t dest, const struct gpu_renderer *r) {
  // Tests run the same loop on another descriptor in the engine process.
  pthread_mutex_lock(&writer);
  output = fd;
  pthread_mutex_unlock(&writer);
  struct gpu_call c;
  uint32_t caps = 0;
  while (gpu_read_all(fd, &c, sizeof c)) {
    struct gpu_reply a = {.seq = c.seq};
    void *data = NULL, *blob;
    switch (c.op) {
      case GPU_READY: break;
      case GPU_CAP_SET:
        r->get_cap_set(c.arg, &a.version, &caps);
        if (caps > GPU_CAP_LIMIT) return;
        a.size = caps;
        break;
      case GPU_CAPS:
        data = calloc(1, caps ? caps : 1);
        if (!data) return;
        r->fill_caps(c.arg, c.flags, data);
        a.size = caps;
        break;
      case GPU_CREATE:
      case GPU_SUBMIT:
        if (c.size > UINT32_MAX) return;
        data = malloc(c.size + 1);
        if (!data || !gpu_read_all(fd, data, c.size)) { free(data); return; }
        ((char *)data)[c.size] = 0;
        a.result = c.op == GPU_CREATE ? r->context_create(c.ctx, (uint32_t)c.size, data, c.arg)
                                      : r->submit_cmd(c.ctx, data, (uint32_t)c.size);
        break;
      case GPU_DESTROY: r->context_destroy(c.ctx); break;
      case GPU_ATTACH: r->ctx_attach_resource(c.ctx, c.res); break;
      case GPU_DETACH: r->ctx_detach_resource(c.ctx, c.res); break;
      case GPU_BLOB: a.result = r->create_blob(c.ctx, c.res, c.arg, c.flags, c.id, c.size); break;
      case GPU_RESOURCE: {
        struct gpu_layout l;
        if (c.size != sizeof l || !gpu_read_all(fd, &l, sizeof l)) return;
        a.result = r->resource_create(c.res, &l);
        break;
      }
      case GPU_TRANSFER: {
        struct gpu_transfer t;
        if (c.size != sizeof t || !gpu_read_all(fd, &t, sizeof t)) return;
        a.result = r->transfer(c.ctx, c.res, c.flags, &t);
        break;
      }
      case GPU_MAP:
        a.result = r->resource_map(c.res, &blob, &a.size);
        if (!a.result && !share(dest, c.seq, blob, a.size)) {
          r->resource_unmap(c.res);
          a.result = -1;
        }
        break;
      case GPU_UNMAP: a.result = r->resource_unmap(c.res); break;
      case GPU_UNREF: r->resource_unref(c.res); break;
      case GPU_FENCE: a.result = r->create_fence(c.ctx, c.arg, c.flags, c.id); break;
      default: return;
    }
    int ok = respond(a, c.op == GPU_CAPS ? data : NULL);
    free(data);
    if (!ok) return;
  }
}

// Seatbelt can deny a signal to a child outside the engine's sandbox.
// Watch EOF independently of gfxstream, including during init and destroy.
static void *watch_engine(void *unused) {
  int queue = kqueue();
  struct kevent ev;
  EV_SET(&ev, GPU_SOCKET, EVFILT_READ, EV_ADD | EV_CLEAR, 0, 0, NULL);
  if (!kevent(queue, &ev, 1, NULL, 0, NULL)) {
    for (;;) {
      int n = kevent(queue, NULL, 0, &ev, 1, NULL);
      if (n < 0 && errno == EINTR) continue;
      if (n < 1 || (ev.flags & (EV_EOF | EV_ERROR))) break;
    }
  }
  kill(getpid(), SIGKILL);
  _exit(1);
}

int dkl_gpu_renderer_main(const char *dir, const char *name) {
  sigset_t faults;
  sigemptyset(&faults);
  sigaddset(&faults, SIGSEGV);
  sigaddset(&faults, SIGBUS);
  sigaddset(&faults, SIGILL);
  signal(SIGSEGV, SIG_DFL);
  signal(SIGBUS, SIG_DFL);
  signal(SIGILL, SIG_DFL);
  pthread_sigmask(SIG_UNBLOCK, &faults, NULL);
  pthread_t watcher;
  mach_port_t service, reply;
  if (pthread_create(&watcher, NULL, watch_engine, NULL) ||
      bootstrap_look_up(bootstrap_port, name, &service) ||
      mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &reply) ||
      !gpu_send_port(service, reply, 1, 0)) return 1;
  mach_port_t dest = gpu_receive_port(reply, 0, getppid());
  mach_port_deallocate(mach_task_self(), service);
  mach_port_mod_refs(mach_task_self(), reply, MACH_PORT_RIGHT_RECEIVE, -1);
  struct gpu_renderer r;
  if (dest && gpu_renderer_load(dir, getenv("DOCKLESS_VMLOG") != NULL, gpu_server_done, &r))
    gpu_server(GPU_SOCKET, dest, &r);
  _exit(0);  // skip gfxstream's static destructors
}
