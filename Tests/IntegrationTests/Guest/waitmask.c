// the waits that take a signal mask (ppoll, pselect6, epoll_pwait, epoll_pwait2): the mask in force while
// they wait, the caller's again after. A signal blocked but pending, unblocked by the call's mask: EINTR at
// once, its handler run. A signal the call's mask blocks: no EINTR, the wait runs out, the handler runs once
// the call is over. epoll_pwait2's timeout a timespec
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/select.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

static volatile int hit;
static void on(int s) { (void)s; hit++; }

static long call(int which, int ep, const sigset_t *m, long ms) {
  struct timespec ts = {ms / 1000, (ms % 1000) * 1000000};
  struct epoll_event ev;
  switch (which) {
    case 0: return syscall(SYS_ppoll, NULL, 0, &ts, m, 8);
    case 1: { struct { const sigset_t *s; size_t n; } d = {m, 8}; return syscall(SYS_pselect6, 0, NULL, NULL, NULL, &ts, &d); }
    case 2: return syscall(SYS_epoll_pwait, ep, &ev, 1, (int)ms, m, 8);
    default: return syscall(441, ep, &ev, 1, &ts, m, 8);
  }
}

static void *later(void *x) {
  usleep(100000);
  pthread_kill(*(pthread_t *)x, SIGUSR1);
  return NULL;
}

int main(void) {
  static const char *name[] = {"ppoll", "pselect6", "epoll_pwait", "epoll_pwait2"};
  signal(SIGUSR1, on);
  int ep = epoll_create1(0);
  sigset_t none, usr1, old;
  sigemptyset(&none);
  sigemptyset(&usr1);
  sigaddset(&usr1, SIGUSR1);
  for (int w = 0; w < 4; w++) {
    // blocked and pending; the call's mask lets it in
    sigprocmask(SIG_BLOCK, &usr1, &old);
    hit = 0;
    raise(SIGUSR1);
    struct timespec a, b;
    clock_gettime(CLOCK_MONOTONIC, &a);
    long r = call(w, ep, &none, 2000);
    int e = errno;
    clock_gettime(CLOCK_MONOTONIC, &b);
    long took = (b.tv_sec - a.tv_sec) * 1000 + (b.tv_nsec - a.tv_nsec) / 1000000;
    sigset_t now;
    sigprocmask(SIG_SETMASK, NULL, &now);
    printf("%-12s let-in r=%ld %s hit=%d quick=%d blocked-after=%d\n", name[w], r, r < 0 ? strerror(e) : "-", hit, took < 1000,
           sigismember(&now, SIGUSR1));
    sigprocmask(SIG_SETMASK, &old, NULL);
    // unblocked; the call's mask keeps it out while it waits
    hit = 0;
    pthread_t me = pthread_self(), th;
    pthread_create(&th, NULL, later, &me);
    r = call(w, ep, &usr1, 300);
    e = errno;
    int during = hit;
    pthread_join(th, NULL);
    printf("%-12s kept-out r=%ld %s during=%d after=%d\n", name[w], r, r < 0 ? strerror(e) : "-", during, hit);
  }
  return 0;
}
