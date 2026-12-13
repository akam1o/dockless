// The engine end of dockless __gpu. The teardown worker and ioctl threads
// share one request slot. The reader never takes gpu_lock or the call lock.
#include "vm.h"
#include "gpu_link.h"
#include <servers/bootstrap.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/wait.h>

extern char **environ;
extern char self_exe[];
static pthread_mutex_t calls = PTHREAD_MUTEX_INITIALIZER, lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t changed = PTHREAD_COND_INITIALIZER;
static struct {
  int fd, started, prepared, stopping;
  pid_t pid;
  mach_port_t port;
  pthread_t reader;
  uint32_t seq, op, caps, timeout_ms;
  struct gpu_reply reply;
  void *payload;
  struct { mach_vm_address_t addr; uint64_t size; } maps[MAXRES];
} remote;

static void reap(pid_t pid) {
  if (pid <= 0) return;
  kill(pid, SIGKILL);
  while (waitpid(pid, NULL, 0) < 0 && errno == EINTR) {}
}

// lock held. shutdown also wakes the child watchdog and a blocked reader.
// Only the reader reaps, so a slow process exit cannot extend an ioctl.
static void lost(const char *why) {
  if (remote.stopping) return;
  remote.stopping = 1;
  shutdown(remote.fd, SHUT_RDWR);
  gpu_device_lost();
  pthread_cond_broadcast(&changed);
  fprintf(stderr, "[dockless gpu] renderer lost (%s), GPU disabled\n", why);
}

static void *read_replies(void *unused) {
  struct gpu_reply a;
  while (gpu_read_all(remote.fd, &a, sizeof a)) {
    if (!a.seq) {
      gpu_fence_done(a.ctx, a.ring, a.ringed, a.id);
      continue;
    }
    pthread_mutex_lock(&lock);
    int valid = remote.seq == a.seq && !remote.reply.seq && !remote.stopping;
    int caps = remote.op == GPU_CAPS;
    if (caps && a.size != remote.caps) valid = 0;
    if (remote.op == GPU_CAP_SET && a.size > GPU_CAP_LIMIT) valid = 0;
    pthread_mutex_unlock(&lock);
    if (!valid) break;
    // Never read into a caller's buffer: its deadline may expire mid-frame.
    void *data = NULL;
    if (caps && a.size) {
      data = malloc(a.size);
      if (!data || !gpu_read_all(remote.fd, data, a.size)) { free(data); break; }
    }
    pthread_mutex_lock(&lock);
    remote.payload = data;
    remote.reply = a;
    pthread_cond_signal(&changed);
    pthread_mutex_unlock(&lock);
  }
  pthread_mutex_lock(&lock);
  lost("connection closed");
  pthread_mutex_unlock(&lock);
  // Let a concurrent sender finish before releasing its descriptor. Nothing
  // that survives a disconnect (notably the blob mappings) needs the port.
  pthread_mutex_lock(&calls);
  pthread_mutex_lock(&lock);
  close(remote.fd);
  remote.fd = -1;
  mach_port_mod_refs(mach_task_self(), remote.port, MACH_PORT_RIGHT_RECEIVE, -1);
  free(remote.payload);
  remote.payload = NULL;
  pthread_mutex_unlock(&lock);
  pthread_mutex_unlock(&calls);
  reap(remote.pid);
  return NULL;
}

static int write_until(const void *p, size_t n, int64_t end) {
  while (n) {
    int64_t left = end - (int64_t)mono_ns();
    if (left <= 0) return 0;
    ssize_t k = send(remote.fd, p, n, MSG_NOSIGNAL | MSG_DONTWAIT);
    if (k < 0 && errno == EINTR) continue;
    if (k < 0 && errno == EAGAIN) {
      struct pollfd f = {remote.fd, POLLOUT, 0};
      int ready = poll(&f, 1, (int)(left / 1000000) + 1);
      if (ready > 0 || (ready < 0 && errno == EINTR)) continue;
    }
    if (k <= 0) return 0;
    p = (const char *)p + k;
    n -= k;
  }
  return 1;
}

static int map_entry(uint32_t res, struct gpu_reply *a) {
  mach_port_t entry = gpu_receive_port(remote.port, a->seq, remote.pid ? remote.pid : getpid());
  if (!entry) return 0;
  mach_vm_address_t addr = 0;
  int rw = VM_PROT_READ | VM_PROT_WRITE;
  int ok = a->size && a->size <= (1ull << 32) &&
      !mach_vm_map(mach_task_self(), &addr, a->size, 0, VM_FLAGS_ANYWHERE, entry, 0, FALSE,
                   rw, rw, VM_INHERIT_NONE);
  mach_port_deallocate(mach_task_self(), entry);
  if (ok) {
    remote.maps[res].addr = addr;
    remote.maps[res].size = a->size;
  }
  return ok;
}

static struct gpu_reply call(struct gpu_call c, const void *in, void *out) {
  struct gpu_reply a = {.result = -1};
  pthread_mutex_lock(&calls);
  pthread_mutex_lock(&lock);
  if (remote.stopping) goto done;
  if (!++remote.seq) remote.seq++;
  c.seq = remote.seq;
  remote.op = c.op;
  remote.reply.seq = 0;
  pthread_mutex_unlock(&lock);
  int64_t end = mono_ns() + (c.op == GPU_DESTROY ? 30000 : remote.timeout_ms) * 1000000ll;
  int ok = write_until(&c, sizeof c, end) && (!in || write_until(in, c.size, end));
  pthread_mutex_lock(&lock);
  while (ok && !remote.stopping && !remote.reply.seq) {
    int64_t left = end - (int64_t)mono_ns();
    if (left <= 0) break;
    struct timespec ts = {left / 1000000000, left % 1000000000};
    pthread_cond_timedwait_relative_np(&changed, &lock, &ts);
  }
  if (!ok || !remote.reply.seq) lost(ok ? "request timed out" : "send failed");
  if (remote.stopping) goto done;
  a = remote.reply;
  if (c.op == GPU_CAP_SET) remote.caps = (uint32_t)a.size;
  if (remote.payload) {
    memcpy(out, remote.payload, a.size);
    free(remote.payload);
    remote.payload = NULL;
  }
  if (c.op == GPU_MAP && !a.result && !map_entry(c.res, &a)) {
    lost("invalid memory entry");
    a.result = -1;
  }
done:
  pthread_mutex_unlock(&lock);
  pthread_mutex_unlock(&calls);
  return a;
}

static void cap_set(uint32_t id, uint32_t *v, uint32_t *size) {
  struct gpu_reply a = call((struct gpu_call){.op = GPU_CAP_SET, .arg = id}, NULL, NULL);
  *v = a.version;
  *size = (uint32_t)a.size;
}
static void caps(uint32_t id, uint32_t v, void *buf) {
  call((struct gpu_call){.op = GPU_CAPS, .arg = id, .flags = v}, NULL, buf);
}
static int create(uint32_t ctx, uint32_t n, const char *name, uint32_t cap) {
  return call((struct gpu_call){.op = GPU_CREATE, .ctx = ctx, .arg = cap, .size = n}, name, NULL).result;
}
static void destroy(uint32_t ctx) {
  call((struct gpu_call){.op = GPU_DESTROY, .ctx = ctx}, NULL, NULL);
}
static void attach(uint32_t ctx, uint32_t res) {
  call((struct gpu_call){.op = GPU_ATTACH, .ctx = ctx, .res = res}, NULL, NULL);
}
static void detach(uint32_t ctx, uint32_t res) {
  call((struct gpu_call){.op = GPU_DETACH, .ctx = ctx, .res = res}, NULL, NULL);
}
static int submit(uint32_t ctx, const void *cmd, uint32_t n) {
  return call((struct gpu_call){.op = GPU_SUBMIT, .ctx = ctx, .size = n}, cmd, NULL).result;
}
static int blob(uint32_t ctx, uint32_t res, uint32_t mem, uint32_t flags, uint64_t id, uint64_t size) {
  return call((struct gpu_call){.op = GPU_BLOB, .ctx = ctx, .res = res, .arg = mem,
                                .flags = flags, .id = id, .size = size}, NULL, NULL).result;
}
static int resource_create(uint32_t res, const struct gpu_layout *l) {
  return call((struct gpu_call){.op = GPU_RESOURCE, .res = res, .size = sizeof *l}, l, NULL).result;
}
static int transfer(uint32_t ctx, uint32_t res, int write, const struct gpu_transfer *t) {
  return call((struct gpu_call){.op = GPU_TRANSFER, .ctx = ctx, .res = res,
                                .flags = write, .size = sizeof *t}, t, NULL).result;
}
static int map(uint32_t res, void **hva, uint64_t *size) {
  struct gpu_reply a = call((struct gpu_call){.op = GPU_MAP, .res = res}, NULL, NULL);
  if (a.result) return a.result;
  *hva = (void *)remote.maps[res].addr;
  *size = a.size;
  return 0;
}
static int unmap(uint32_t res) {
  // The engine's mapping survives renderer death until the last owner leaves.
  mach_vm_deallocate(mach_task_self(), remote.maps[res].addr, remote.maps[res].size);
  remote.maps[res].addr = 0;
  return call((struct gpu_call){.op = GPU_UNMAP, .res = res}, NULL, NULL).result;
}
static void unref(uint32_t res) {
  call((struct gpu_call){.op = GPU_UNREF, .res = res}, NULL, NULL);
}
static int fence(uint32_t ctx, uint32_t ring, int ringed, uint64_t id) {
  return call((struct gpu_call){.op = GPU_FENCE, .ctx = ctx, .arg = ring,
                                .flags = ringed, .id = id}, NULL, NULL).result;
}
int gpu_remote_renderer(struct gpu_renderer *out) {
  if (!remote.prepared) return 0;
  *out = (struct gpu_renderer){cap_set, caps, create, destroy, attach, detach, submit, blob, map, unmap, unref,
                               resource_create, transfer, fence};
  return 1;
}

int gpu_remote_start(int fd, mach_port_t port, pid_t pid, uint32_t timeout_ms) {
  remote.fd = fd;
  remote.port = port;
  remote.pid = pid;
  remote.timeout_ms = timeout_ms;
  if (pthread_create(&remote.reader, NULL, read_replies, NULL)) {
    fprintf(stderr, "[dockless gpu] cannot start renderer reader\n");
    close(fd);
    reap(pid);
    mach_port_mod_refs(mach_task_self(), port, MACH_PORT_RIGHT_RECEIVE, -1);
    return 0;
  }
  if (pid) pthread_detach(remote.reader);
  remote.started = 1;
  remote.prepared = !call((struct gpu_call){.op = GPU_READY}, NULL, NULL).result;
  return remote.prepared;
}

// Only the in-task test server is joined and reused.
void gpu_remote_reset(void) {
  if (!remote.started || remote.pid) return;
  pthread_mutex_lock(&lock);
  remote.stopping = 1;
  if (remote.fd >= 0) shutdown(remote.fd, SHUT_RDWR);
  pthread_mutex_unlock(&lock);
  pthread_join(remote.reader, NULL);
  for (int i = 1; i < MAXRES; i++) if (remote.maps[i].addr)
    mach_vm_deallocate(mach_task_self(), remote.maps[i].addr, remote.maps[i].size);
  memset(&remote, 0, sizeof remote);
}

static int spawn_renderer(pid_t *pid, int fd, const char *dir, char *name) {
  posix_spawn_file_actions_t actions;
  posix_spawnattr_t attr;
  if (posix_spawnattr_init(&attr)) return 0;
  if (posix_spawn_file_actions_init(&actions)) { posix_spawnattr_destroy(&attr); return 0; }
  pid_t spawned;
  char *argv[] = {self_exe, "__gpu", (char *)dir, name, NULL};
  int ok = !posix_spawnattr_setflags(&attr, POSIX_SPAWN_CLOEXEC_DEFAULT) &&
           !posix_spawn_file_actions_adddup2(&actions, fd, GPU_SOCKET) &&
           !posix_spawn_file_actions_addinherit_np(&actions, STDERR_FILENO) &&
           !posix_spawn(&spawned, self_exe, &actions, &attr, argv, environ);
  if (ok) *pid = spawned;
  posix_spawn_file_actions_destroy(&actions);
  posix_spawnattr_destroy(&attr);
  return ok;
}

// sys_init saved run.c's canonical selfreal in self_exe. Do all bootstrap
// operations before enter_sandbox and publish the node before acknowledging startup.
int gpu_prepare(const char *dir) {
  if (!dir) return 1;
  char name[128];
  snprintf(name, sizeof name, "dev.dockless.gpu.%d.%08x%08x", getpid(), arc4random(), arc4random());
  int pair[2] = {-1, -1};
  pid_t pid = 0;
  mach_port_t service = 0, child = 0, port = 0;
  if (bootstrap_check_in(bootstrap_port, name, &service) ||
      mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &port) ||
      socketpair(AF_UNIX, SOCK_STREAM, 0, pair) ||
      fcntl(pair[0], F_SETFD, FD_CLOEXEC) ||
      !spawn_renderer(&pid, pair[1], dir, name)) goto fail;
  close(pair[1]);
  pair[1] = -1;
  child = gpu_receive_port(service, 0, pid);
  if (!child || !gpu_send_port(child, port, 1, 0)) goto fail;
  mach_port_deallocate(mach_task_self(), child);
  mach_port_mod_refs(mach_task_self(), service, MACH_PORT_RIGHT_RECEIVE, -1);
  if (!gpu_remote_start(pair[0], port, pid, 10000) || !gpu_on()) {
    fprintf(stderr, "[dockless gpu] renderer failed to start\n");
    return 0;
  }
  // GPU engines acknowledge initialization on the reverse side of the signal socket.
  return dkl_control_fd < 0 || write(dkl_control_fd, "1", 1) == 1;
fail:
  fprintf(stderr, "[dockless gpu] renderer rendezvous failed\n");
  if (child) mach_port_deallocate(mach_task_self(), child);
  if (port) mach_port_mod_refs(mach_task_self(), port, MACH_PORT_RIGHT_RECEIVE, -1);
  if (service) mach_port_mod_refs(mach_task_self(), service, MACH_PORT_RIGHT_RECEIVE, -1);
  if (pair[0] >= 0) close(pair[0]);
  if (pair[1] >= 0) close(pair[1]);
  reap(pid);
  return 0;
}
