// pdeath: PR_SET_PDEATHSIG as Linux has it. The signal comes to a child when the thread that made it ends:
// its parent's process exiting, or only that thread (the process going on); it is the thread's own (a fork's
// child has none), PR_GET_PDEATHSIG reads it, a signal past 64 is EINVAL, a change of the effective ids
// (setuid) clears it, and one set after the parent has gone is never sent.
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/fsuid.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <unistd.h>

static int out[2];  // the children's reports (the signal, its si_pid), read by the first process
static void got(int s, siginfo_t *si, void *uc) {
  (void)uc;
  char b[5] = {(char)s};
  memcpy(b + 1, &si->si_pid, 4);
  write(out[1], b, 5);
}
static void on_usr1(void) {
  struct sigaction sa;
  memset(&sa, 0, sizeof sa);
  sa.sa_sigaction = got;
  sa.sa_flags = SA_SIGINFO;
  sigaction(SIGUSR1, &sa, 0);
}

// a child of the caller's that asks for SIGUSR1 when its parent (thread) goes, says it is ready on ready[1],
// and waits for it (reporting it on out), or for 2 s (reporting nothing)
static pid_t child(int ready) {
  pid_t c = fork();
  if (c) return c;
  on_usr1();
  prctl(PR_SET_PDEATHSIG, SIGUSR1);
  write(ready, "r", 1);
  for (int i = 0; i < 200; i++) usleep(10000);
  _exit(0);
}

static int from;  // the last report's si_pid
static int got_within(int ms) {  // the signal a child reported: its number, or 0
  struct timeval tv = {ms / 1000, (ms % 1000) * 1000};
  fd_set rs;
  FD_ZERO(&rs);
  FD_SET(out[0], &rs);
  char b[5] = {0};
  if (select(out[0] + 1, &rs, 0, 0, &tv) > 0) read(out[0], b, 5);
  memcpy(&from, b + 1, 4);
  return b[0];
}

static int ready_fd;
static void *maker(void *a) {  // a thread that makes a child, then ends (the process going on)
  char r;
  int rp[2];
  pipe(rp);
  ready_fd = rp[1];
  child(rp[1]);
  read(rp[0], &r, 1);
  return a;
}

int main(void) {
  pipe(out);
  char r;
  // the parent process ends: its child gets the signal
  int rp[2];
  pipe(rp);
  pid_t p = fork();
  if (!p) {
    child(rp[1]);
    read(rp[0], &r, 1);
    _exit(0);  // (the parent: gone once its child is ready)
  }
  waitpid(p, 0, 0);
  int g = got_within(1000);
  printf("process %d\n", g);
  // only the thread that made it ends: the child gets the signal, the process goes on
  pthread_t t;
  pthread_create(&t, 0, maker, 0);
  pthread_join(t, 0);
  g = got_within(1000);
  printf("thread %d\n", g);
  // the thread's own: read back; none in a fork's child; past 64 EINVAL
  prctl(PR_SET_PDEATHSIG, SIGUSR2);
  int mine = 0, childs = -1;
  prctl(PR_GET_PDEATHSIG, &mine);
  int cp[2];
  pipe(cp);
  if (!fork()) {
    int v = -1;
    prctl(PR_GET_PDEATHSIG, &v);
    write(cp[1], &v, sizeof v);
    _exit(0);
  }
  read(cp[0], &childs, sizeof childs);
  errno = 0;
  int bad = prctl(PR_SET_PDEATHSIG, 65);
  printf("get %d fork %d bad %d %d\n", mine, childs, bad, errno == EINVAL);
  // setuid clears it (as root, to 1000)
  if (!fork()) {
    prctl(PR_SET_PDEATHSIG, SIGUSR1);
    int before = 0, after = -1;
    prctl(PR_GET_PDEATHSIG, &before);
    setuid(1000);
    prctl(PR_GET_PDEATHSIG, &after);
    write(cp[1], &before, sizeof before);
    write(cp[1], &after, sizeof after);
    _exit(0);
  }
  int before = -1, after = -1;
  read(cp[0], &before, sizeof before);
  read(cp[0], &after, sizeof after);
  printf("setuid %d %d\n", before, after);
  // setfsuid clears it too, whatever it answers (the fs id before: 1000 here, not 0)
  if (!fork()) {
    setfsuid(1000);
    prctl(PR_SET_PDEATHSIG, SIGUSR1);
    int b = 0, a = -1;
    prctl(PR_GET_PDEATHSIG, &b);
    int old = setfsuid(2000);
    prctl(PR_GET_PDEATHSIG, &a);
    write(cp[1], &b, sizeof b);
    write(cp[1], &a, sizeof a);
    write(cp[1], &old, sizeof old);
    _exit(0);
  }
  int fb = -1, fa = -1, fold = -1;
  read(cp[0], &fb, sizeof fb);
  read(cp[0], &fa, sizeof fa);
  read(cp[0], &fold, sizeof fold);
  printf("setfsuid %d %d %d\n", fb, fa, fold);
  // set after the parent has gone: never sent
  pipe(rp);
  p = fork();
  if (!p) {
    pid_t c = fork();
    if (!c) {
      read(rp[0], &r, 1);  // (the parent gone by then)
      on_usr1();
      prctl(PR_SET_PDEATHSIG, SIGUSR1);
      for (int i = 0; i < 50; i++) usleep(10000);
      _exit(0);
    }
    _exit(0);
  }
  waitpid(p, 0, 0);
  write(rp[1], "g", 1);
  printf("late %d\n", got_within(700));
  return 0;
}
