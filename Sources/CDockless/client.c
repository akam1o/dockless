// `dockless run --exec ROOT ARGV`: docker exec's process, made in the container's engine (one started with
// --accept-execs: vm/exec.c) rather than in an engine of its own, so that it is the container's like the rest.
// This process hands the engine its stdin, stdout and stderr, the command and how to run it, then stands for
// the process: the signals it is sent are passed on, and it ends as the process does, with its exit code.
// With a terminal (-t, its stdin a pty, taken as its controlling terminal if it has none yet),
// what the pty's line discipline sends it (^C, ^\, ^Z, a resize, the hangup) is for the exec's terminal.
#include "run.h"
#include <dispatch/dispatch.h>
#include <sys/ioctl.h>
#include <sys/un.h>
#include <termios.h>

static int xfd = -1;

static void send_rec(char op, int v) {
  struct dkl_xrec r = {.op = op, .v = v};
  for (size_t off = 0; off < sizeof r;) {
    ssize_t k = write(xfd, (char *)&r + off, sizeof r - off);
    if (k > 0) off += (size_t)k;
    else if (k < 0 && errno == EINTR) continue;
    else return;
  }
}

static int tty_mode;
static void relay(int sig) {
  switch (sig) {  // (Linux's numbers)
    case SIGTERM: send_rec('s', 15); break;
    case SIGUSR1: send_rec('s', 9); break;  // (the monitor's: the process killed, which a SIGKILL of this one could not pass on)
    case SIGINT: send_rec(tty_mode ? 'f' : 's', 2); break;
    case SIGQUIT: send_rec(tty_mode ? 'f' : 's', 3); break;
    case SIGTSTP: send_rec(tty_mode ? 'f' : 's', 20); break;
    case SIGWINCH: if (tty_mode) send_rec('f', 28); break;
    case SIGHUP: if (tty_mode) send_rec('h', 0); else send_rec('s', 1); break;
    default: break;  // SIGTTIN, SIGTTOU: this process neither reads nor stops
  }
}

// the fields: flags, ids, groups, working directory, argc, argv..., the environment (each NUL-terminated)
static char *message(int tty, const char *ids, const char *groups, const char *cwd, char **envp, char *const argv[], size_t *len) {
  size_t n = 0;
  int argc = 0;
  char num[16];
  while (argv[argc]) argc++;
  snprintf(num, sizeof num, "%d", argc);
  const char *head[5] = {tty ? "t" : "", ids, groups, cwd, num};
  for (int k = 0; k < 5; k++) n += strlen(head[k]) + 1;
  for (int k = 0; k < argc; k++) n += strlen(argv[k]) + 1;
  for (char **e = envp; e && *e; e++) n += strlen(*e) + 1;
  char *m = malloc(n), *p = m;
  if (!m) return NULL;
  for (int k = 0; k < 5; k++) p = stpcpy(p, head[k]) + 1;
  for (int k = 0; k < argc; k++) p = stpcpy(p, argv[k]) + 1;
  for (char **e = envp; e && *e; e++) p = stpcpy(p, *e) + 1;
  *len = n;
  return m;
}

int dkl_exec_client(pid_t engine, const char *root, const char *ids, const char *groups, int tty, char **envp, char *const argv[]) {
  char rootbuf[PATH_MAX], path[1100], cwd[PATH_MAX];
  if (!realpath(root, rootbuf)) { fprintf(stderr, "dockless: exec: %s: %s\n", root, strerror(errno)); return 125; }
  if (dkl_exec_socket_path(rootbuf, path, sizeof path)) { fprintf(stderr, "dockless: exec: no place for the container's socket\n"); return 125; }
  // the working directory: this process's (the monitor's chdir), the root when it is outside it, as for an engine
  if (!getcwd(cwd, sizeof cwd) || strncmp(cwd, rootbuf, strlen(rootbuf)) || (cwd[strlen(rootbuf)] && cwd[strlen(rootbuf)] != '/')) strlcpy(cwd, rootbuf, sizeof cwd);
  // (--workdir's, a guest path as it is, '=' before it: a name store's root has no host directory for it)
  if (dkl_workdir) snprintf(cwd, sizeof cwd, "=%s", dkl_workdir);
  if (tty && !isatty(0)) { fprintf(stderr, "dockless: -t: the input device is not a TTY\n"); return 125; }
  // the engine: there while the container runs. Right after its start (a health check's first probe, an exec
  // the moment the container is up) it may not be listening yet: a few seconds' tries
  struct sockaddr_un a = {.sun_family = AF_UNIX};
  strlcpy(a.sun_path, path, sizeof a.sun_path);
  a.sun_len = sizeof a;
  for (int tries = 0;; tries++) {
    if (engine > 0 && kill(engine, 0) && errno == ESRCH) return 137;
    xfd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (xfd < 0) { fprintf(stderr, "dockless: exec: socket: %s\n", strerror(errno)); return 126; }
    if (!connect(xfd, (struct sockaddr *)&a, sizeof a)) break;
    int e = errno;
    close(xfd);
    if ((e != ENOENT && e != ECONNREFUSED) || tries == 100) {
      fprintf(stderr, "dockless: exec: the container's engine takes no execs (not running, or started by an older dockless: restart the container)\n");
      return 126;
    }
    usleep(50000);
  }
  if (engine > 0) {  // a restart can put a new engine at the same path while the client retries
    pid_t peer = 0;
    socklen_t size = sizeof peer;
    if (getsockopt(xfd, SOL_LOCAL, LOCAL_PEERPID, &peer, &size) || peer != engine) { close(xfd); return 137; }
  }
  fcntl(xfd, F_SETFD, FD_CLOEXEC);
  int one = 1;
  setsockopt(xfd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
  if (tty) {
    // the pty this process's controlling terminal, for its line discipline's signals to come here: the
    // monitor's posix_spawn makes it a session's leader with the pty open, which takes none by itself
    if (tcgetpgrp(0) < 0) ioctl(0, TIOCSCTTY, 0);
    // Darwin's own status line (^T) and delayed suspend (^Y) are not Linux's, as for an engine's terminal
    struct termios t;
    if (!tcgetattr(0, &t)) {
      t.c_lflag |= NOKERNINFO;
      t.c_cc[VSTATUS] = t.c_cc[VDSUSP] = _POSIX_VDISABLE;
      tcsetattr(0, TCSANOW, &t);
    }
  }
  // the signals passed on, from before the process is there: ignored here (this process neither ends nor
  // stops by them) and seen by dispatch sources, as the engine's own terminal's (vm/tty.c), which see one the
  // kernel would drop too (a default-ignored SIGWINCH; the line discipline's SIGTSTP for a process group it
  // takes as orphaned). Their queue held till the whole request is sent: a record written amid it would break it
  dispatch_queue_t rq = dispatch_queue_create("dockless.exec.signals", DISPATCH_QUEUE_SERIAL);
  dispatch_suspend(rq);
  int sigs[] = {SIGTERM, SIGUSR1, SIGINT, SIGQUIT, SIGTSTP, SIGWINCH, SIGHUP, SIGTTIN, SIGTTOU};
  for (size_t k = 0; k < sizeof sigs / sizeof *sigs; k++) {
    int sig = sigs[k];
    signal(sig, SIG_IGN);
    dispatch_source_t ds = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, (uintptr_t)sig, 0, rq);
    dispatch_source_set_event_handler(ds, ^{
      for (unsigned long n = dispatch_source_get_data(ds); n; n--) relay(sig);
    });
    dispatch_resume(ds);
  }
  tty_mode = tty;

  size_t len;
  char *m = message(tty, ids, groups, cwd, envp, argv, &len);
  if (!m) return 126;
  struct dkl_xhdr h = {.magic = DKL_EXEC_MAGIC, .proto = DKL_EXEC_PROTO, .len = (uint32_t)len};
  struct iovec iov[2] = {{&h, sizeof h}, {m, len}};
  union { struct cmsghdr c; char b[CMSG_SPACE(3 * sizeof(int))]; } cm;
  memset(&cm, 0, sizeof cm);
  struct msghdr msg = {.msg_iov = iov, .msg_iovlen = 2, .msg_control = cm.b, .msg_controllen = sizeof cm.b};
  struct cmsghdr *c = CMSG_FIRSTHDR(&msg);
  c->cmsg_level = SOL_SOCKET;
  c->cmsg_type = SCM_RIGHTS;
  c->cmsg_len = CMSG_LEN(3 * sizeof(int));
  int fds[3] = {0, 1, 2};
  memcpy(CMSG_DATA(c), fds, sizeof fds);
  // (the fds go with the first bytes; what sendmsg left is the rest of the fields)
  size_t total = sizeof h + len, sent = 0;
  while (sent < total) {
    ssize_t k;
    if (!sent) k = sendmsg(xfd, &msg, 0);
    else if (sent < sizeof h) k = write(xfd, (char *)&h + sent, sizeof h - sent);
    else k = write(xfd, m + (sent - sizeof h), total - sent);
    if (k < 0 && errno == EINTR) continue;
    if (k <= 0) { fprintf(stderr, "dockless: exec: the container's engine went away\n"); return 126; }
    sent += (size_t)k;
  }
  free(m);
  dispatch_resume(rq);  // (the signals relayed only now)
  // what the engine says: its pid, then its wait status; or why there is none
  char buf[sizeof(struct dkl_xrec)];
  size_t have = 0;
  for (;;) {
    ssize_t k = read(xfd, buf + have, sizeof buf - have);
    if (k < 0 && errno == EINTR) continue;
    if (k <= 0) return 137;  // the engine gone with the process (the container stopped): killed, as Docker has it
    have += (size_t)k;
    if (have < sizeof buf) continue;
    have = 0;
    struct dkl_xrec r;
    memcpy(&r, buf, sizeof r);
    switch (r.op) {
      case 'x': return (r.v & 0x7f) ? 128 + (r.v & 0x7f) : (r.v >> 8) & 0xff;
      case 'e': return r.v;
      case 'v':
        fprintf(stderr, "dockless: exec: the container's engine is another dockless's (exec version %d, not %d): restart the container\n", r.v, DKL_EXEC_PROTO);
        return 126;
      default: break;  // 'p': its pid
    }
  }
}
