// eintr: a handled signal (its handler SA_RESTART, as signal() sets it) during a call that waits. Linux
// ends the waits for readiness, for a signal and the sleeps with EINTR whatever SA_RESTART says, and runs
// a read again: ppoll of nothing (pause's), of a pipe, pselect6, epoll_pwait, nanosleep, rt_sigsuspend,
// a futex wait with a timeout; a pipe's read, restarted, gets what is written after the signal. And a
// signal pending as a ppoll starts: what is ready is its result, not EINTR (Linux looks at the fds first).
#define _GNU_SOURCE
#include <errno.h>
#include <linux/futex.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/mman.h>
#include <sys/select.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

static volatile int got;
static void on(int s) { got = s; }

// SIGALRM every 20 ms from now, until done(): one the guest is held up past (a loaded machine) is
// followed by the next, so the call is interrupted whenever it waits
static void soon(void) {
  struct itimerval it = {{0, 20000}, {0, 20000}};
  setitimer(ITIMER_REAL, &it, 0);
}
static void done(void) {
  struct itimerval it = {{0, 0}, {0, 0}};
  setitimer(ITIMER_REAL, &it, 0);
}

static void show(const char *what, long r) {
  int e = errno;
  done();
  printf("%s %s\n", what, r < 0 && e == EINTR && got == SIGALRM ? "EINTR" : "other");
  got = 0;
}

int main(void) {
  signal(SIGALRM, on);
  int p[2];
  pipe(p);
  soon();
  show("ppoll-none", syscall(SYS_ppoll, 0, 0, 0, 0, 8));
  struct pollfd pf = {p[0], POLLIN, 0};
  soon();
  show("ppoll-pipe", syscall(SYS_ppoll, &pf, 1, 0, 0, 8));
  fd_set rs;
  FD_ZERO(&rs);
  FD_SET(p[0], &rs);
  soon();
  show("pselect6", syscall(SYS_pselect6, p[0] + 1, &rs, 0, 0, 0, 0));
  int ep = epoll_create1(0);
  struct epoll_event ev = {EPOLLIN, {0}}, out;
  epoll_ctl(ep, EPOLL_CTL_ADD, p[0], &ev);
  soon();
  show("epoll_pwait", syscall(SYS_epoll_pwait, ep, &out, 1, -1, 0, 8));
  struct timespec ts = {5, 0};
  soon();
  show("nanosleep", syscall(SYS_nanosleep, &ts, &ts));
  sigset_t none;
  sigemptyset(&none);
  soon();
  show("rt_sigsuspend", syscall(SYS_rt_sigsuspend, &none, 8));
  int fw = 0;
  struct timespec fto = {5, 0};
  soon();
  show("futex-timeout", syscall(SYS_futex, &fw, FUTEX_WAIT_PRIVATE, 0, &fto, 0, 0));
  // a signal pending as ppoll starts (blocked, then let in by ppoll's mask): a ready fd is the result
  sigset_t alrm, old;
  sigemptyset(&alrm);
  sigaddset(&alrm, SIGALRM);
  sigprocmask(SIG_BLOCK, &alrm, &old);
  raise(SIGALRM);
  write(p[1], "r", 1);
  struct pollfd rf = {p[0], POLLIN, 0};
  long rr = syscall(SYS_ppoll, &rf, 1, 0, &old, 8);
  printf("ready %ld %d\n", rr, rf.revents == POLLIN);
  sigprocmask(SIG_SETMASK, &old, 0);
  char drop;
  read(p[0], &drop, 1);
  got = 0;
  // what is left of a timeout written back: by a signal (some 5 s of 5 s), by the time up (none)
  struct timespec pt = {5, 0}, st6 = {5, 0}, gone = {0, 10000000};
  soon();
  long pr = syscall(SYS_ppoll, &pf, 1, &pt, 0, 8);
  done();
  soon();
  long sr = syscall(SYS_pselect6, p[0] + 1, &rs, 0, 0, &st6, 0);
  done();
  long tr = syscall(SYS_ppoll, &pf, 1, &gone, 0, 8);
  printf("left ppoll %ld %d pselect6 %ld %d timed-out %ld %d\n", pr, pt.tv_sec == 4 && pt.tv_nsec > 500000000, sr,
         st6.tv_sec == 4 && st6.tv_nsec > 500000000, tr, !gone.tv_sec && !gone.tv_nsec);
  got = 0;
  // a timeout in a page only readable: the result kept, nothing written (Linux's too); one of 10^10 s,
  // what is left of it whole
  write(p[1], "q", 1);
  struct timespec *ro = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  ro->tv_sec = 5;
  mprotect(ro, 4096, PROT_READ);
  long rop = syscall(SYS_ppoll, &pf, 1, ro, 0, 8);
  struct timespec huge = {10000000000LL, 0};
  long hp = syscall(SYS_ppoll, &pf, 1, &huge, 0, 8);
  printf("read-only %ld %d huge %ld %d\n", rop, ro->tv_sec == 5, hp, huge.tv_sec == 9999999999LL || huge.tv_sec == 10000000000LL);
  read(p[0], &drop, 1);
  // a timeout not readable: EFAULT, as Linux's ppoll and pselect6 give
  long bf = syscall(SYS_ppoll, &pf, 1, (void *)8, 0, 8);
  int bfe = errno;
  long bs = syscall(SYS_pselect6, p[0] + 1, &rs, 0, 0, (void *)8, 0);
  printf("bad-timeout %ld %d %ld %d\n", bf, bfe == EFAULT, bs, errno == EFAULT);
  // a read: run again after the handler, what the child writes after the signal read
  if (!fork()) {
    usleep(100000);
    write(p[1], "z", 1);
    _exit(0);
  }
  soon();
  char c = 0;
  long n = read(p[0], &c, 1);
  done();
  printf("read %ld %c %d\n", n, c, got == SIGALRM);
  return 0;
}
