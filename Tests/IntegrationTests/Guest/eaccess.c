// eaccess: access(2) asks as the real ids, faccessat2's AT_EACCESS as the ones files are reached as (the
// effective ones', but by setfsuid). Root with only its effective ids another's: what the real root may read,
// access says it may; AT_EACCESS that the other ids may not. /etc/shadow: 0640, root's.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <unistd.h>
#include <sys/syscall.h>

static int eaccess_(const char *p, int mode) { return syscall(439, AT_FDCWD, p, mode, AT_EACCESS) ? -errno : 0; }  // faccessat2

int main(void) {
  if (setresgid(-1, 1000, -1) || setresuid(-1, 1000, -1)) { perror("setresuid"); return 1; }  // (the gid too: shadow is root's group's here)
  int a = access("/etc/shadow", R_OK) ? -errno : 0;
  int e = eaccess_("/etc/shadow", R_OK);
  int x = access("/etc/shadow", X_OK) ? -errno : 0;  // (root's x: only what some x bit gives)
  int f = eaccess_("/etc/os-release", R_OK);         // (0644: anyone)
  if (setresuid(-1, 0, -1)) { perror("setresuid back"); return 1; }
  int b = eaccess_("/etc/shadow", R_OK);
  printf("access=%d eaccess=%d x=%d other=%d back=%d\n", a, e, x, f, b);
  return 0;
}
