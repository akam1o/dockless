// docker exec: a process the container's engine makes for a client, as Linux's runc makes one in the
// container's namespaces. The engine (--accept-execs) listens on a unix socket in dockless's private
// directory, named after its root; a client (`dockless run --exec ROOT ARGV`: the exec's monitor runs it
// where it ran an engine of its own before) hands it its stdin, stdout and stderr (SCM_RIGHTS) with the
// command, its environment, working directory and ids, and whether it has a terminal. The process is the
// container's like any other: one pid namespace, one /proc, its sockets, eventfds and futexes the others'.
// It is in a session of its own, its parent none (ppid 0, as runc's exec is to the container), its
// orphans the container's init's; the engine waits for it and tells the client its wait status.
//
// What the client sends after (each an 8-byte record: an op and a number) is what it was sent itself: a
// signal for the process ('s'), a signal its terminal's line discipline sent for the foreground group
// ('f'), its terminal's hangup ('h'). Its going away (killed, its monitor gone) leaves the process
// running, as a docker exec's client's does.
//
// A client and engine of another dockless may not agree on any of this: the first record says which
// version of it the client speaks, and an engine that speaks another answers with its own instead (the
// client tells the container to be restarted).
#include "vm.h"
#include <sys/socket.h>
#include <sys/un.h>

int dkl_accept_execs = 0;
static int xlisten = -1;
static char xpath[1100];
static dev_t xdev;
static ino_t xino;

// the socket's path for a root (the client's too): the private directory's x.<FNV-1a of the root>
int dkl_exec_socket_path(const char *root, char *out, size_t n) {
  const char *priv = sys_private_dir();
  if (!priv || !root || !root[0]) return -1;
  uint64_t h = 1469598103934665603ull;
  for (const char *s = root; *s; s++) h = (h ^ (uint8_t)*s) * 1099511628211ull;
  int k = snprintf(out, n, "%s/x.%016llx", priv, (unsigned long long)h);
  return k < 0 || (size_t)k >= n || (size_t)k >= sizeof(((struct sockaddr_un *)0)->sun_path) ? -1 : 0;
}

// the socket file gone with the engine, if it is still this one's (a restart's engine binds its own)
static void unlisten(void) {
  struct stat st;
  if (xpath[0] && !lstat(xpath, &st) && st.st_dev == xdev && st.st_ino == xino) unlink(xpath);
}

int vm_exec_listen(void) {
  if (!dkl_accept_execs) return 0;
  if (dkl_exec_socket_path(sys_root_path(), xpath, sizeof xpath)) { xpath[0] = 0; fprintf(stderr, "dockless: --accept-execs: no place for the socket\n"); return -1; }
  struct sockaddr_un a = {.sun_family = AF_UNIX};
  strlcpy(a.sun_path, xpath, sizeof a.sun_path);
  a.sun_len = sizeof a;
  int s = socket(AF_UNIX, SOCK_STREAM, 0);
  if (s < 0) return -1;
  fcntl(s, F_SETFD, FD_CLOEXEC);
  struct stat st;
  if (!lstat(xpath, &st) && S_ISSOCK(st.st_mode)) unlink(xpath);  // a socket an engine of the root's left (killed)
  if (bind(s, (struct sockaddr *)&a, sizeof a) || listen(s, 64) || lstat(xpath, &st)) {
    fprintf(stderr, "dockless: --accept-execs: %s: %s\n", xpath, strerror(errno));
    close(s);
    xpath[0] = 0;
    return -1;
  }
  xdev = st.st_dev;
  xino = st.st_ino;
  xlisten = s;
  atexit(unlisten);
  return 0;
}
const char *vm_exec_socket(void) { return xlisten >= 0 ? xpath : NULL; }

// a bare command name in envp's PATH (Linux's default PATH when it has none), as runc looks for an exec's:
// the first regular file with an execute bit, its guest path in found; -2 none
// (cwd: the guest directory a relative entry is in, an empty one that directory itself, as runc's lookup
// after its chdir)
int vm_find_program(const char *name, char **envp, const char *cwd, char *found, size_t n) {
  const char *pv = "/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin";
  for (char **e = envp; e && *e; e++) if (!strncmp(*e, "PATH=", 5)) pv = *e + 5;
  char dirs[4096];
  strlcpy(dirs, pv, sizeof dirs);
  char *rest = dirs, *d;
  while ((d = strsep(&rest, ":"))) {
    char guest[4096];
    int len;
    if (d[0] == '/') len = snprintf(guest, sizeof guest, "%s/%s", d, name);
    else len = snprintf(guest, sizeof guest, "%s/%s%s%s", !strcmp(cwd, "/") ? "" : cwd, d, d[0] ? "/" : "", name);
    if (len < 0 || (size_t)len >= sizeof guest) continue;
    if (sys_guest_executable(guest)) { strlcpy(found, guest, n); return 0; }  // (the guest's mode: a name store's host objects are 0600)
  }
  return -2;
}

// ---- a client's connection: the thread that made its process waits for its end (and reaps it); a dispatch
// source reads what the client sends meanwhile. Whichever is done last closes it.
struct xconn {
  int fd, pid, term, done, refs;  // done: the process reaped (proc_lock): nothing more for it
  char buf[sizeof(struct dkl_xrec)];
  size_t have;
};
static void xput(struct xconn *x) {
  if (__atomic_sub_fetch(&x->refs, 1, __ATOMIC_ACQ_REL)) return;
  close(x->fd);
  free(x);
}
static void xsend(int fd, char op, int32_t v) {
  struct dkl_xrec r = {.op = op, .v = v};
  for (size_t off = 0; off < sizeof r;) {
    ssize_t k = write(fd, (char *)&r + off, sizeof r - off);
    if (k > 0) off += (size_t)k;
    else if (k < 0 && errno == EINTR) continue;
    else return;  // (the client gone: nothing to tell)
  }
}
// proc_lock held
static void xrecord(struct xconn *x, const struct dkl_xrec *r) {
  if (x->done || r->v < 0 || r->v > 64) return;
  proc_t *p = proc_by_pid(x->pid);
  switch (r->op) {
    case 's':  // from outside the container: SI_USER, no pid of its
      if (p && !p->zombie && r->v) { struct sinfo si = {0, 0, 0, 0, 0}; signal_proc_from(p, r->v, &si); }
      break;
    case 'f': if (r->v) vm_tty_signal(x->term, r->v, 0); break;
    case 'h': vm_tty_signal(x->term, 0, 1); break;
  }
}
static dispatch_source_t xwatch(struct xconn *x) {
  dispatch_source_t src = dispatch_source_create(DISPATCH_SOURCE_TYPE_READ, (uintptr_t)x->fd, 0, dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0));
  dispatch_source_set_event_handler(src, ^{
    char b[256];
    ssize_t k = read(x->fd, b, sizeof b);
    if (k <= 0) {
      if (k == 0 || (errno != EAGAIN && errno != EINTR)) dispatch_source_cancel(src);
      return;
    }
    pthread_mutex_lock(&proc_lock);
    for (ssize_t i = 0; i < k; i++) {
      x->buf[x->have++] = b[i];
      if (x->have == sizeof x->buf) { struct dkl_xrec r; memcpy(&r, x->buf, sizeof r); xrecord(x, &r); x->have = 0; }
    }
    pthread_mutex_unlock(&proc_lock);
  });
  dispatch_source_set_cancel_handler(src, ^{ xput(x); dispatch_release(src); });
  return src;
}

// EOF must dispose of the source while the waiter still owns the connection.
static void watch_finalized(void *ctx) {
  dispatch_semaphore_t done = ctx;
  dispatch_semaphore_signal(done);
  dispatch_release(done);
}
int dkl_test_exec_watch(void) {
  int fds[2];
  if (socketpair(AF_UNIX, SOCK_STREAM, 0, fds)) return -1;
  struct xconn *x = calloc(1, sizeof *x);
  if (!x) { close(fds[0]); close(fds[1]); return -1; }
  x->fd = fds[0];
  x->refs = 2;
  dispatch_semaphore_t done = dispatch_semaphore_create(0);
  dispatch_retain(done);
  dispatch_source_t src = xwatch(x);
  dispatch_set_context(src, done);
  dispatch_set_finalizer_f(src, watch_finalized);
  dispatch_resume(src);
  close(fds[1]);
  int ok = !dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) && fcntl(x->fd, F_GETFD) >= 0;
  dispatch_release(done);
  xput(x);
  return ok ? 0 : -1;
}

// the first message whole (its header, then its fields), and the fds that came with it
static int xread(int c, void *buf, size_t n, int fds[3], int *nfd) {
  size_t off = 0;
  while (off < n) {
    struct iovec iov = {(char *)buf + off, n - off};
    union { struct cmsghdr h; char b[CMSG_SPACE(3 * sizeof(int))]; } cm;
    struct msghdr m = {.msg_iov = &iov, .msg_iovlen = 1, .msg_control = fds ? cm.b : NULL, .msg_controllen = fds ? sizeof cm.b : 0};
    ssize_t k = recvmsg(c, &m, 0);
    if (k < 0 && errno == EINTR) continue;
    if (k <= 0) return -1;
    for (struct cmsghdr *h = fds ? CMSG_FIRSTHDR(&m) : NULL; h; h = CMSG_NXTHDR(&m, h))
      if (h->cmsg_level == SOL_SOCKET && h->cmsg_type == SCM_RIGHTS)
        for (size_t i = 0; i < (h->cmsg_len - CMSG_LEN(0)) / sizeof(int); i++) {
          int fd = ((int *)CMSG_DATA(h))[i];
          if (*nfd < 3) fds[(*nfd)++] = fd; else close(fd);
        }
    off += (size_t)k;
  }
  return 0;
}

// Resolve the working directory before searching PATH. A failed chdir ends the exec.
int vm_exec_cwd(int err, const char *cwd, char *host, char *guest) {
  int r = sys_chdir_path(cwd, host, guest);
  if (!r) return 0;
  int e = r == -40 ? ELOOP : r == -36 ? ENAMETOOLONG : -r;
  dprintf(err, "dockless: exec: chdir to cwd \"%s\" failed: %s\n", cwd, strerror(e));
  return r == -2 || r == -20 ? 127 : 126;
}

static void *serve(void *arg) {
  int c = (int)(intptr_t)arg;
  int fds[3] = {-1, -1, -1}, nfd = 0;
  char *msg = NULL, **argv = NULL, **envp = NULL;
  uid_t u;
  gid_t g;
  struct dkl_xhdr h;
  int one = 1;
  setsockopt(c, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
  if (getpeereid(c, &u, &g) || u != getuid()) goto out;  // the same user's dockless only
  if (xread(c, &h, sizeof h, fds, &nfd) || h.magic != DKL_EXEC_MAGIC) goto out;
  if (h.proto != DKL_EXEC_PROTO) { xsend(c, 'v', DKL_EXEC_PROTO); goto out; }
  if (nfd != 3 || h.len > (64u << 20) || !(msg = malloc(h.len + 1)) || xread(c, msg, h.len, NULL, NULL)) goto out;
  msg[h.len] = 0;
  // the fields: flags ("t": a terminal), ids, groups, working directory (host path), argc, argv..., then the environment
  char *f[5];
  size_t at = 0;
  for (int k = 0; k < 5; k++) { if (at >= h.len) goto out; f[k] = msg + at; at += strlen(msg + at) + 1; }
  int argc = atoi(f[4]);
  if (argc < 1 || argc > 65536) goto out;
  argv = calloc((size_t)argc + 1, sizeof *argv);
  for (int k = 0; k < argc; k++) { if (at >= h.len) goto out; argv[k] = msg + at; at += strlen(msg + at) + 1; }
  size_t ne = 0;
  for (size_t p = at; p < h.len; p += strlen(msg + p) + 1) ne++;
  envp = calloc(ne + 1, sizeof *envp);
  for (size_t k = 0; k < ne; k++) { envp[k] = msg + at; at += strlen(msg + at) + 1; }
  int tty = strchr(f[0], 't') != NULL;

  int err = dup(fds[2]);  // what goes wrong, said where the exec's stderr goes
  char gc[4096];
  if (f[3][0] == '=') strlcpy(gc, f[3] + 1, sizeof gc);  // (a guest path: client.c)
  else sys_host_to_guest(f[3], gc, sizeof gc);
  proc_t *p = calloc(1, sizeof *p);
  p->dump_filter = 0x33;
  rlim_init(p);  // (the container's, as runc gives an exec)
  p->ids = *sys_ids();
  ids_set(&p->ids, f[1]);
  ids_set_groups(&p->ids, f[2]);
  // its user's, from here to its start (its working directory's and its program's checks, as runc's are made
  // after it takes the exec's user): this thread's identities, the caps an exec gives them
  struct dkl_caps xcaps = *sys_caps();
  ids_exec_caps(&p->ids, &xcaps);
  dkl_ids_cur = &p->ids;
  dkl_caps_cur = &xcaps;
  int status = vm_exec_cwd(err, gc, p->cwd, p->gcwd);
  char found[4096];
  const char *path = argv[0];
  if (!status && !strchr(path, '/')) {
    if (vm_find_program(path, envp, p->gcwd, found, sizeof found)) {
      dprintf(err, "dockless: exec: \"%s\": executable file not found in $PATH\n", path);
      status = 127;
    } else path = found;
  }
  if (status) {
    dkl_ids_cur = NULL;
    dkl_caps_cur = NULL;
    xsend(c, 'e', status);
    close(err);
    free(p);
    goto out;
  }
  p->files = calloc(1, sizeof *p->files);
  p->files->users = 1;
  struct xconn *x = calloc(1, sizeof *x);
  x->fd = c;
  x->term = -1;
  pthread_mutex_lock(&proc_lock);
  for (int k = 0; k < 3; k++) { fd_adopt(p, fds[k], 0); fds[k] = -1; }  // (its 0, 1 and 2)
  p->pid = p->pgid = p->sid = alloc_pid();
  if (p->pid < 0 || proc_add(p)) {
    files_put(p->files);
    pthread_mutex_unlock(&proc_lock);
    dprintf(err, "dockless: exec: the container has as many processes as it can\n");
    xsend(c, 'e', 126);
    close(err);
    free(p); free(x);
    goto out;
  }
  x->pid = p->pid;
  if (tty) x->term = vm_tty_attach(fd_host(p, 0), p->sid);  // its controlling terminal, its group in the foreground
  pthread_mutex_unlock(&proc_lock);
  int r = proc_launch(p, path, argv, envp);
  dkl_ids_cur = NULL;
  dkl_caps_cur = NULL;
  if (r) {
    dprintf(err, "dockless: exec: \"%s\": %s\n", argv[0], strerror(r == -2 ? ENOENT : r == -13 ? EACCES : r == -8 ? ENOEXEC : r == -40 ? ELOOP : -r));
    pthread_mutex_lock(&proc_lock);
    if (p->files) files_put(p->files);  // (none once its start failed: ended then, as a process ends)
    p->files = NULL;
    vm_tty_detach(x->term);
    proc_reap_locked(p);
    pthread_mutex_unlock(&proc_lock);
    xsend(c, 'e', r == -2 || r == -20 ? 127 : 126);  // (as runc's: not found, or not runnable)
    close(err);
    free(x);
    goto out;
  }
  close(err);
  xsend(c, 'p', x->pid);
  x->refs = 2;
  dispatch_resume(xwatch(x));
  pthread_mutex_lock(&proc_lock);
  while (!p->zombie || p->ntasks) pthread_cond_wait(&proc_cond, &proc_lock);
  int st = p->status;
  x->done = 1;
  proc_reap_locked(p);
  pthread_mutex_unlock(&proc_lock);
  xsend(c, 'x', st);
  xput(x);
  free(msg); free(argv); free(envp);
  return NULL;
out:
  for (int k = 0; k < 3; k++) if (fds[k] >= 0) close(fds[k]);
  close(c);
  free(msg); free(argv); free(envp);
  return NULL;
}

static void *accepting(void *arg) {
  (void)arg;
  for (;;) {
    int c = accept(xlisten, NULL, NULL);
    if (c < 0 && (errno == EMFILE || errno == ENFILE || errno == ENOBUFS || errno == ENOMEM)) { usleep(100000); continue; }  // (till one is free)
    if (c < 0) { if (errno == EINTR || errno == ECONNABORTED) continue; return NULL; }
    fcntl(c, F_SETFD, FD_CLOEXEC);
    pthread_t th;
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&at, 1 << 20);
    if (pthread_create(&th, &at, serve, (void *)(intptr_t)c)) close(c);
    pthread_attr_destroy(&at);
  }
}

void vm_exec_serve(void) {
  if (xlisten < 0) return;
  pthread_t th;
  pthread_create(&th, NULL, accepting, NULL);
  pthread_detach(th);
}
