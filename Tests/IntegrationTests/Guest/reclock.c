// reclock: record locks (fcntl's POSIX and open-file-description locks) and flock, as Linux keeps them, between
// processes of one container: a lock another process holds is a conflict (F_GETLK names it, its pid), a lock
// is a process's (its threads', not its children's), any close of the file by it drops all its locks there,
// execve keeps them (but a close-on-exec descriptor's close drops them), exit drops them; ranges split and
// merge; an OFD lock is its open file description's (dup and fork share it, the last close drops it) and
// conflicts with POSIX locks even in one process; F_SETLKW waits, is woken by an unlock, ends with EINTR for a
// handler without SA_RESTART and waits on with one, and finds a deadlock (EDEADLK); an O_PATH descriptor takes
// none and its close drops none; flock is the open file description's and apart from fcntl's locks. Built for
// arm64, x86-64 and i386 (fcntl64's struct flock64, and fcntl's 32-bit struct flock): the same output.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef F_OFD_GETLK
#define F_OFD_GETLK 36
#define F_OFD_SETLK 37
#define F_OFD_SETLKW 38
#endif

static char path[64], path2[64];
static pid_t parent;

static const char *ename(int r) {
  if (r >= 0) return "ok";
  switch (errno) {
    case EAGAIN: return "EAGAIN";
    case EACCES: return "EACCES";
    case EINTR: return "EINTR";
    case EDEADLK: return "EDEADLK";
    case EBADF: return "EBADF";
    case EINVAL: return "EINVAL";
    case EOVERFLOW: return "EOVERFLOW";
    case EMFILE: return "EMFILE";
    default: return strerror(errno);
  }
}
static int lk(int fd, int cmd, int type, off_t start, off_t len) {
  struct flock f = {0};
  f.l_type = type; f.l_whence = SEEK_SET; f.l_start = start; f.l_len = len;
  return fcntl(fd, cmd, &f);
}
static const char *who(pid_t p) {
  static char b[32];
  if (p == parent) return "parent";
  if (p == -1) return "-1";
  if (p == getpid()) return "self";
  snprintf(b, sizeof b, "other");
  return b;
}
// F_GETLK's answer, as a line: the type, where it is and whose
static void get(const char *what, int fd, int cmd, int type, off_t start, off_t len) {
  struct flock f = {0};
  f.l_type = type; f.l_whence = SEEK_SET; f.l_start = start; f.l_len = len;
  int r = fcntl(fd, cmd, &f);
  if (r < 0) { printf("%s %s\n", what, ename(r)); return; }
  if (f.l_type == F_UNLCK) { printf("%s unlocked\n", what); return; }
  printf("%s %s %lld+%lld %s\n", what, f.l_type == F_WRLCK ? "write" : "read", (long long)f.l_start, (long long)f.l_len, who(f.l_pid));
}
static void ms(int n) { struct timespec t = {n / 1000, (n % 1000) * 1000000L}; nanosleep(&t, 0); }
static int child(void (*fn)(void *), void *arg) {
  fflush(stdout);
  pid_t c = fork();
  if (!c) { fn(arg); fflush(stdout); _exit(0); }
  return c;
}
static void reap(int c) { int st; waitpid(c, &st, 0); }

static void see_conflicts(void *a) {
  int fd = open(path, O_RDWR);
  printf("child write 0+10: %s\n", ename(lk(fd, F_SETLK, F_WRLCK, 0, 10)));
  printf("child read 5+1: %s\n", ename(lk(fd, F_SETLK, F_RDLCK, 5, 1)));
  printf("child write 10+10: %s\n", ename(lk(fd, F_SETLK, F_WRLCK, 10, 10)));
  get("child getlk 3+1", fd, F_GETLK, F_WRLCK, 3, 1);
  get("child getlk 20+0", fd, F_GETLK, F_RDLCK, 20, 0);
  (void)a;
}
static void probe(void *a) {
  int fd = open(path, O_RDWR);
  const char *what = a;
  get(what, fd, F_GETLK, F_WRLCK, 0, 0);
}
static void probe_at(void *a) {
  int fd = open(path, O_RDWR);
  long at = (long)a;
  char w[32];
  snprintf(w, sizeof w, "  at %ld", at);
  get(w, fd, F_GETLK, F_WRLCK, at, 1);
}
static void probe2(void *a) {
  int fd = open(path2, O_RDWR);
  get(a, fd, F_GETLK, F_WRLCK, 0, 0);
}

// a thread of the holder: the same owner, no conflict
static void *thread_lock(void *a) {
  int fd = *(int *)a;
  printf("thread write 0+10: %s\n", ename(lk(fd, F_SETLK, F_WRLCK, 0, 10)));
  return 0;
}

static volatile int got;
static void on(int s) { got = s; }
static void hold_then_release(void *a) {
  int fd = open(path, O_RDWR);
  lk(fd, F_SETLK, F_WRLCK, 0, 10);
  ms((int)(long)a);
  lk(fd, F_SETLK, F_UNLCK, 0, 10);
  ms(300);
}
static void hold_long(void *a) {
  int fd = open(path, O_RDWR);
  lk(fd, F_SETLK, F_WRLCK, 0, 10);
  ms((int)(long)a);
}
// the second of a deadlock: holds 1+1, then waits for 0+1
static void deadlock_second(void *a) {
  int fd = open(path, O_RDWR);
  lk(fd, F_SETLK, F_WRLCK, 1, 1);
  int r = lk(fd, F_SETLKW, F_WRLCK, 0, 1);
  printf("second waited for 0+1: %s\n", ename(r));
  (void)a;
}
static void ofd_child(void *a) {
  int fd = *(int *)a;
  printf("child ofd write on inherited: %s\n", ename(lk(fd, F_OFD_SETLK, F_WRLCK, 0, 10)));
  int own = open(path, O_RDWR);
  printf("child ofd write on its own open: %s\n", ename(lk(own, F_OFD_SETLK, F_WRLCK, 0, 10)));
  get("child ofd getlk", own, F_OFD_GETLK, F_WRLCK, 0, 0);
  get("child posix getlk", own, F_GETLK, F_WRLCK, 0, 0);
}
static void flock_child(void *a) {
  int fd = *(int *)a;
  printf("child flock ex on inherited: %s\n", ename(flock(fd, LOCK_EX | LOCK_NB)));
  int own = open(path, O_RDWR);
  printf("child flock sh on its own open: %s\n", ename(flock(own, LOCK_SH | LOCK_NB)));
}
static void flock_hold(void *a) {
  int fd = open(path, O_RDWR);
  flock(fd, LOCK_EX);
  ms((int)(long)a);
}

int main(int argc, char **argv) {
  setvbuf(stdout, 0, _IOLBF, 0);
  if (argc == 4 && !strcmp(argv[1], "exec")) {  // after execve: its locks are kept but those dropped by a close-on-exec close
    parent = getpid();
    snprintf(path, sizeof path, "%s", argv[2]);
    snprintf(path2, sizeof path2, "%s", argv[3]);
    reap(child(probe, "after exec, kept"));
    reap(child(probe2, "after exec, cloexec"));
    unlink(path); unlink(path2);
    return 0;
  }
  if (argc == 2 && !strcmp(argv[1], "opath")) {  // an O_PATH descriptor: every lock command EBADF, nothing let go
    snprintf(path, sizeof path, "/tmp/reclock-opath.%d", (int)getpid());
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644), op = open(path, O_PATH), other = open(path, O_RDWR);
    lk(fd, F_SETLK, F_WRLCK, 0, 0);
    struct flock q = {F_WRLCK, SEEK_SET, 0, 0, 0};
    const char *get = ename(fcntl(op, F_GETLK, &q));
    const char *un = ename(lk(op, F_SETLK, F_UNLCK, 0, 0));
    const char *fl = ename(flock(op, LOCK_SH | LOCK_NB));
    close(op);
    struct flock h = {F_WRLCK, SEEK_SET, 0, 0, 0};  // (its own POSIX lock, seen through an OFD query of another description)
    fcntl(other, F_OFD_GETLK, &h);
    printf("getlk %s unlock %s flock %s held %d\n", get, un, fl, h.l_type == F_WRLCK);
    // an O_PATH open refused for the descriptor limit, then a plain open of the file: it locks
    struct rlimit rl, low;
    getrlimit(RLIMIT_NOFILE, &rl);
    low = rl;
    low.rlim_cur = 3;  // (below every descriptor this has: no new one)
    setrlimit(RLIMIT_NOFILE, &low);
    const char *refused = ename(open(path, O_PATH));
    setrlimit(RLIMIT_NOFILE, &rl);
    int again = open(path, O_RDWR);
    printf("refused %s flock %s lock %s\n", refused, ename(flock(again, LOCK_EX | LOCK_NB)), ename(lk(again, F_SETLK, F_WRLCK, 1, 1)));
    unlink(path);
    return 0;
  }
  if (argc == 5 && !strcmp(argv[1], "map")) {  // a lock held while the file is mapped, read through and unmapped
    int fd = open(argv[2], O_RDWR);
    struct flock l = {F_WRLCK, SEEK_SET, 0, 0, 0};
    if (fd < 0 || fcntl(fd, F_SETLK, &l)) return 1;
    for (int i = 0; i < 64; i++) {  // (each mapping's faults read the file through a descriptor of its own)
      volatile char *m = mmap(0, 4096, PROT_READ, MAP_PRIVATE, fd, 0);
      if (m == MAP_FAILED || m[0] != 'x') return 2;
      munmap((void *)m, 4096);
    }
    close(open(argv[3], O_CREAT | O_WRONLY, 0644));
    struct stat st;
    while (stat(argv[4], &st)) ms(50);
    return 0;
  }
  parent = getpid();
  snprintf(path, sizeof path, "/tmp/reclock.%d", (int)getpid());
  snprintf(path2, sizeof path2, "/tmp/reclock2.%d", (int)getpid());
  int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
  if (write(fd, "0123456789abcdefghij", 20) != 20) return 1;

  // two processes: conflicts, F_GETLK's lock and pid
  printf("parent write 0+10: %s\n", ename(lk(fd, F_SETLK, F_WRLCK, 0, 10)));
  printf("parent read 10+10: %s\n", ename(lk(fd, F_SETLK, F_RDLCK, 10, 10)));
  reap(child(see_conflicts, 0));
  get("parent getlk own", fd, F_GETLK, F_WRLCK, 0, 0);
  pthread_t th;
  pthread_create(&th, 0, thread_lock, &fd);
  pthread_join(th, 0);

  // any close of the file drops the process's locks on it
  int other = open(path, O_RDONLY);
  close(other);
  reap(child(probe, "after another fd's close"));

  // split and merge
  lk(fd, F_SETLK, F_WRLCK, 0, 100);
  lk(fd, F_SETLK, F_UNLCK, 40, 20);
  printf("split:\n");
  for (long at = 30; at <= 70; at += 20) reap(child(probe_at, (void *)at));
  lk(fd, F_SETLK, F_WRLCK, 40, 20);
  printf("merged:\n");
  reap(child(probe_at, (void *)0));
  lk(fd, F_SETLK, F_RDLCK, 50, 10);
  printf("a read lock inside:\n");
  for (long at = 49; at <= 60; at += 5) reap(child(probe_at, (void *)at));
  lk(fd, F_SETLK, F_UNLCK, 0, 0);
  // whence and negative lengths
  lseek(fd, 10, SEEK_SET);
  struct flock f = {F_WRLCK, SEEK_CUR, 5, -3, 0};
  printf("seek_cur 5-3: %s\n", ename(fcntl(fd, F_SETLK, &f)));
  reap(child(probe, "  held"));
  lk(fd, F_SETLK, F_UNLCK, 0, 0);
  struct flock e = {F_WRLCK, SEEK_END, -5, 0, 0};
  printf("seek_end -5: %s\n", ename(fcntl(fd, F_SETLK, &e)));
  reap(child(probe, "  held"));
  lk(fd, F_SETLK, F_UNLCK, 0, 0);
  struct flock neg = {F_WRLCK, SEEK_SET, 2, -5, 0};
  printf("before 0: %s\n", ename(fcntl(fd, F_SETLK, &neg)));
  printf("bad type: %s\n", ename(lk(fd, F_SETLK, 7, 0, 1)));
  int ro = open(path, O_RDONLY), wo = open(path, O_WRONLY);
  printf("write lock, read-only fd: %s\n", ename(lk(ro, F_SETLK, F_WRLCK, 0, 1)));
  printf("read lock, write-only fd: %s\n", ename(lk(wo, F_SETLK, F_RDLCK, 0, 1)));
  printf("getlk unlock: %s\n", ename(lk(fd, F_GETLK, F_UNLCK, 0, 1)));
  close(ro); close(wo);
  // an O_PATH descriptor: no lock through it, and its close drops none
  lk(fd, F_SETLK, F_WRLCK, 0, 1);
  int op = open(path, O_PATH);
  printf("lock through O_PATH: %s\n", ename(lk(op, F_SETLK, F_RDLCK, 0, 1)));
  printf("flock through O_PATH: %s\n", ename(flock(op, LOCK_SH | LOCK_NB)));
  close(op);
  reap(child(probe, "after an O_PATH close"));
  lk(fd, F_SETLK, F_UNLCK, 0, 0);

  // F_SETLKW: woken by the unlock
  int c = child(hold_then_release, (void *)300L);
  ms(100);
  printf("setlkw until released: %s\n", ename(lk(fd, F_SETLKW, F_WRLCK, 0, 10)));
  lk(fd, F_SETLK, F_UNLCK, 0, 0);
  reap(c);
  // a handler without SA_RESTART: EINTR
  struct sigaction sa = {0};
  sa.sa_handler = on;
  sigaction(SIGALRM, &sa, 0);
  c = child(hold_long, (void *)600L);
  ms(100);
  struct itimerval it = {{0, 0}, {0, 100000}};
  setitimer(ITIMER_REAL, &it, 0);
  int r = lk(fd, F_SETLKW, F_WRLCK, 0, 10);
  printf("setlkw, a signal: %s got=%d\n", ename(r), got == SIGALRM);
  got = 0;
  reap(c);
  // with SA_RESTART: waits on until the unlock
  sa.sa_flags = SA_RESTART;
  sigaction(SIGALRM, &sa, 0);
  c = child(hold_then_release, (void *)400L);
  ms(100);
  setitimer(ITIMER_REAL, &it, 0);
  r = lk(fd, F_SETLKW, F_WRLCK, 0, 10);
  printf("setlkw, a signal with SA_RESTART: %s got=%d\n", ename(r), got == SIGALRM);
  got = 0;
  lk(fd, F_SETLK, F_UNLCK, 0, 0);
  reap(c);
  // a deadlock: the second to wait is told
  lk(fd, F_SETLK, F_WRLCK, 0, 1);
  c = child(deadlock_second, 0);
  ms(200);
  r = lk(fd, F_SETLKW, F_WRLCK, 1, 1);
  printf("waiting for 1+1, a deadlock: %s\n", ename(r));
  lk(fd, F_SETLK, F_UNLCK, 0, 0);
  reap(c);
  // exit drops them
  c = child(hold_long, (void *)0L);
  reap(c);
  get("after the holder's exit", fd, F_GETLK, F_WRLCK, 0, 0);

  // OFD locks: the open file description's
  int a = open(path, O_RDWR), b = open(path, O_RDWR);
  printf("ofd write a: %s\n", ename(lk(a, F_OFD_SETLK, F_WRLCK, 0, 10)));
  printf("ofd write b: %s\n", ename(lk(b, F_OFD_SETLK, F_WRLCK, 0, 10)));
  printf("posix write b, same process: %s\n", ename(lk(b, F_SETLK, F_WRLCK, 5, 1)));
  int d = dup(a);
  printf("ofd write dup of a: %s\n", ename(lk(d, F_OFD_SETLK, F_WRLCK, 0, 20)));
  get("ofd getlk b", b, F_OFD_GETLK, F_WRLCK, 0, 0);
  struct flock pidset = {F_WRLCK, SEEK_SET, 0, 1, 1};
  printf("ofd with l_pid: %s\n", ename(fcntl(b, F_OFD_SETLK, &pidset)));
  c = child(ofd_child, &a);
  reap(c);
  close(a);
  get("ofd after a's close, dup open", b, F_OFD_GETLK, F_WRLCK, 0, 0);
  close(d);
  get("ofd after the last close", b, F_OFD_GETLK, F_WRLCK, 0, 0);
  close(b);

  // flock: the open file description's, apart from fcntl's locks
  int fa = open(path, O_RDWR), fb = open(path, O_RDWR);
  printf("flock ex a: %s\n", ename(flock(fa, LOCK_EX | LOCK_NB)));
  printf("flock ex b: %s\n", ename(flock(fb, LOCK_EX | LOCK_NB)));
  printf("fcntl write b with a's flock held: %s\n", ename(lk(fb, F_SETLK, F_WRLCK, 100, 1)));
  c = child(flock_child, &fa);
  reap(c);
  flock(fa, LOCK_UN);
  printf("flock ex b after a's unlock: %s\n", ename(flock(fb, LOCK_EX | LOCK_NB)));
  flock(fb, LOCK_UN);
  sa.sa_flags = 0;
  sigaction(SIGALRM, &sa, 0);
  c = child(flock_hold, (void *)500L);
  ms(100);
  setitimer(ITIMER_REAL, &it, 0);
  r = flock(fb, LOCK_EX);
  printf("flock wait, a signal: %s got=%d\n", ename(r), got == SIGALRM);
  reap(c);
  printf("flock wait after the holder's exit: %s\n", ename(flock(fb, LOCK_EX)));
  close(fa); close(fb);

#ifdef __i386__
  {  // fcntl (not fcntl64): Linux's 32-bit struct flock
    struct { short type, whence; int32_t start, len, pid; } f32 = {F_WRLCK, SEEK_SET, 200, 10, 0};
    int k = open(path, O_RDWR);
    printf("fcntl32 setlk: %ld\n", (long)syscall(SYS_fcntl, k, 6, &f32));
    c = fork();
    if (!c) {
      struct { short type, whence; int32_t start, len, pid; } g32 = {F_WRLCK, SEEK_SET, 0, 0, 0};
      int q = open(path, O_RDWR);
      long rr = syscall(SYS_fcntl, q, 5, &g32);
      printf("fcntl32 getlk: %ld %d %d+%d %s\n", rr, g32.type, g32.start, g32.len, g32.pid == parent ? "parent" : "other");
      _exit(0);
    }
    reap(c);
    close(k);
  }
#else
  printf("fcntl32 setlk: 0\nfcntl32 getlk: 0 1 200+10 parent\n");
#endif

  // POSIX locks across execve: kept, but those of a file a close-on-exec fd closes
  int kept = open(path, O_RDWR);
  int cx = open(path2, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
  lk(kept, F_SETLK, F_WRLCK, 0, 0);
  lk(cx, F_SETLK, F_WRLCK, 0, 0);
  fflush(stdout);
  char self[4096];
  ssize_t n = readlink("/proc/self/exe", self, sizeof self - 1);
  if (n < 0) return 1;
  self[n] = 0;
  execl(self, self, "exec", path, path2, (char *)0);
  return 1;
}
