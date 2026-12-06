// waitid: an exit and a signal reported as siginfo, WNOHANG with nothing yet, WNOWAIT leaving the
// child to be reaped again, and ECHILD with no children left.
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

int main(void) {
  siginfo_t si;
  pid_t a = fork();
  if (!a) _exit(7);
  memset(&si, 0, sizeof si);
  int r = waitid(P_PID, a, &si, WEXITED | WNOWAIT);
  printf("nowait=%d pid_ok=%d code=%d status=%d ", r, si.si_pid == a, si.si_code == CLD_EXITED, si.si_status);
  memset(&si, 0, sizeof si);
  r = waitid(P_ALL, 0, &si, WEXITED);
  printf("again=%d pid_ok=%d ", r, si.si_pid == a);
  pid_t b = fork();
  if (!b) { pause(); _exit(0); }
  memset(&si, 0, sizeof si);
  r = waitid(P_PID, b, &si, WEXITED | WNOHANG);
  printf("nohang=%d pid=%d ", r, si.si_pid);
  kill(b, SIGTERM);
  memset(&si, 0, sizeof si);
  r = waitid(P_PID, b, &si, WEXITED);
  printf("killed=%d code=%d sig=%d ", r, si.si_code == CLD_KILLED, si.si_status);
  pid_t c = fork();  // in a group of its own: waiting on group 1 (ours) must not take it
  if (!c) { setpgid(0, 0); _exit(3); }
  setpgid(c, c);
  usleep(100000);
  memset(&si, 0, sizeof si);
  r = waitid(P_PGID, getpgrp(), &si, WEXITED | WNOHANG);
  printf("group=%d,%d ", r, si.si_pid);
  r = waitid(P_PGID, c, &si, WEXITED);
  printf("own=%d ", r == 0 && si.si_pid == c);
  r = waitid(P_ALL, 0, &si, WEXITED);
  printf("none=%d errno_ok=%d\n", r, errno == ECHILD);
  return 0;
}
