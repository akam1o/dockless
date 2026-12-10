// what a signal carries (si_code, who sent it, a value, a child's status) to a handler, sigtimedwait and
// signalfd, as Linux gives it: one line each, compared with Docker's on arm64 Linux
#define _GNU_SOURCE
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/signalfd.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static volatile int code, sender, uid, status, value, hits;
static void on(int s, siginfo_t *i, void *u) {
  (void)s; (void)u;
  code = i->si_code; sender = i->si_pid; uid = (int)i->si_uid; status = i->si_status; value = i->si_value.sival_int; hits++;
}
static volatile int rt_n, rt_sum;
static void on_rt(int s, siginfo_t *i, void *u) { (void)s; (void)u; rt_n++; rt_sum += i->si_value.sival_int; }
static void handle(int s) {
  struct sigaction a = {0};
  a.sa_sigaction = on; a.sa_flags = SA_SIGINFO | SA_RESTART;
  sigaction(s, &a, NULL);
}
static void got(const char *what, pid_t want) { printf("%-16s code=%d from=%d uid=%d\n", what, code, sender == want, uid); }

int main(void) {
  setvbuf(stdout, NULL, _IONBF, 0);
  pid_t me = getpid();
  handle(SIGUSR1); handle(SIGUSR2);
  kill(me, SIGUSR1);
  got("kill", me);
  raise(SIGUSR2);
  got("raise", me);
  sigqueue(me, SIGUSR1, (union sigval){.sival_int = 42});
  printf("%-16s code=%d from=%d value=%d\n", "sigqueue", code, sender == me, value);
  // a child's end, by its exit and by a signal; a stop
  handle(SIGCHLD);
  pid_t c = fork();
  if (!c) _exit(7);
  while (waitpid(c, NULL, 0) < 0) {}
  printf("%-16s code=%d from=%d status=%d\n", "child exit", code, sender == c, status);
  c = fork();
  if (!c) { pause(); _exit(0); }
  usleep(100000);
  kill(c, SIGSTOP);
  usleep(200000);
  printf("%-16s code=%d from=%d status=%d\n", "child stop", code, sender == c, status);
  kill(c, SIGKILL);
  while (waitpid(c, NULL, 0) < 0) {}
  printf("%-16s code=%d from=%d status=%d\n", "child killed", code, sender == c, status);
  signal(SIGCHLD, SIG_DFL);
  // sigtimedwait: the first sender kept while it stays pending
  sigset_t s;
  sigemptyset(&s); sigaddset(&s, SIGUSR1); sigaddset(&s, SIGUSR2);
  sigprocmask(SIG_BLOCK, &s, NULL);
  c = fork();
  if (!c) { kill(getppid(), SIGUSR1); _exit(0); }
  waitpid(c, NULL, 0);
  kill(me, SIGUSR1);
  siginfo_t i;
  struct timespec ts = {1, 0};
  sigset_t one; sigemptyset(&one); sigaddset(&one, SIGUSR1);
  int r = sigtimedwait(&one, &i, &ts);
  printf("%-16s sig=%d code=%d first=%d\n", "sigtimedwait", r, i.si_code, i.si_pid == c);
  // signalfd
  sigset_t two; sigemptyset(&two); sigaddset(&two, SIGUSR2);
  int fd = signalfd(-1, &two, 0);
  sigqueue(me, SIGUSR2, (union sigval){.sival_int = 99});
  struct signalfd_siginfo si;
  read(fd, &si, sizeof si);
  printf("%-16s sig=%u code=%d from=%d int=%d\n", "signalfd", si.ssi_signo, si.ssi_code, (pid_t)si.ssi_pid == me, si.ssi_int);
  sigprocmask(SIG_UNBLOCK, &s, NULL);
  // a timer's
  timer_t t;
  struct sigevent ev = {0};
  ev.sigev_notify = SIGEV_SIGNAL; ev.sigev_signo = SIGUSR1; ev.sigev_value.sival_int = 7;
  timer_create(CLOCK_MONOTONIC, &ev, &t);
  struct itimerspec it = {{0, 0}, {0, 50000000}};
  hits = 0;
  timer_settime(t, 0, &it, NULL);
  while (!hits) usleep(10000);
  printf("%-16s code=%d value=%d\n", "timer", code, value);
  // PR_SET_PDEATHSIG: from the parent that went
  int p[2];
  pipe(p);
  pid_t mid = fork();
  if (!mid) {
    if (!fork()) {
      handle(SIGUSR1);
      hits = 0;
      prctl(PR_SET_PDEATHSIG, SIGUSR1);
      write(p[1], "r", 1);
      while (!hits) usleep(10000);
      char line[64];
      int n = snprintf(line, sizeof line, "%d %d\n", code, sender);
      write(p[1], line, n);
      _exit(0);
    }
    char b;
    read(p[0], &b, 1);
    _exit(0);
  }
  char b, line[64] = {0};
  usleep(300000);
  waitpid(mid, NULL, 0);
  read(p[0], line, sizeof line - 1);
  int pc = 0, pp = 0;
  sscanf(line, "%d %d", &pc, &pp);
  printf("%-16s code=%d from=%d\n", "pdeathsig", pc, pp == mid);
  (void)b;
  // a real-time signal sent three times while blocked: three, each with its value (a standard one: one)
  rt_n = rt_sum = 0;
  struct sigaction ra = {0};
  ra.sa_sigaction = on_rt; ra.sa_flags = SA_SIGINFO;
  sigaction(SIGRTMIN, &ra, NULL);
  sigset_t rt;
  sigemptyset(&rt); sigaddset(&rt, SIGRTMIN);
  sigprocmask(SIG_BLOCK, &rt, NULL);
  for (int k = 1; k <= 3; k++) sigqueue(me, SIGRTMIN, (union sigval){.sival_int = k});
  sigprocmask(SIG_UNBLOCK, &rt, NULL);
  printf("%-16s count=%d sum=%d\n", "realtime", rt_n, rt_sum);
  return 0;
}
