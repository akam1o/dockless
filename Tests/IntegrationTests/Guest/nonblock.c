// O_NONBLOCK set and read back with fcntl on inotify and signalfd fds, as Java's WatchService sets it
// (inotify_init, then F_SETFL): an empty read is EAGAIN then, and F_GETFL says so; O_APPEND is kept, and
// the access modes are Linux's (inotify read-only, signalfd read-write); O_DIRECT is EINVAL, O_DIRECTORY
// and O_ASYNC not kept; FIONBIO sets the same flag
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/signalfd.h>
#include <unistd.h>

static int nb(int fd) { return (fcntl(fd, F_GETFL) & O_NONBLOCK) != 0; }
static const char *empty_read(int fd) {
  char b[256];
  ssize_t n = read(fd, b, sizeof b);
  return n < 0 && errno == EAGAIN ? "EAGAIN" : n < 0 ? "error" : "data";
}

int main(void) {
  int i = inotify_init();
  printf("inotify=%d", nb(i));
  fcntl(i, F_SETFL, fcntl(i, F_GETFL) | O_NONBLOCK);
  printf(",%d,%s", nb(i), empty_read(i));
  fcntl(i, F_SETFL, (fcntl(i, F_GETFL) & ~O_NONBLOCK) | O_APPEND);
  printf(",%d,%d,%d", nb(i), (fcntl(i, F_GETFL) & O_APPEND) != 0, fcntl(i, F_GETFL) & O_ACCMODE);
  int dr = fcntl(i, F_SETFL, O_DIRECT) == -1 && errno == EINVAL;
  fcntl(i, F_SETFL, O_DIRECTORY | O_ASYNC);
  printf(",%d,%d,%d", dr, (fcntl(i, F_GETFL) & O_DIRECTORY) != 0, (fcntl(i, F_GETFL) & O_ASYNC) != 0);
  int noatime = fcntl(i, F_SETFL, O_NOATIME) == 0 && (fcntl(i, F_GETFL) & O_NOATIME);  // as root
  fcntl(i, F_SETFL, 0);
  printf(",%d", noatime);
  int on = 1, off = 0;
  ioctl(i, FIONBIO, &on);
  printf(",%d,%s", nb(i), empty_read(i));
  ioctl(i, FIONBIO, &off);
  printf(",%d,%d", nb(i), ioctl(i, FIONBIO, (int *)0) == -1 && errno == EFAULT);
  int i1 = inotify_init1(IN_NONBLOCK);
  printf(" init1=%d,%s", nb(i1), empty_read(i1));

  sigset_t s;
  sigemptyset(&s);
  sigaddset(&s, SIGUSR1);
  sigprocmask(SIG_BLOCK, &s, NULL);
  int f = signalfd(-1, &s, 0);
  printf(" signalfd=%d,%d", nb(f), (fcntl(f, F_GETFL) & O_ACCMODE) == O_RDWR);
  fcntl(f, F_SETFL, fcntl(f, F_GETFL) | O_NONBLOCK);
  printf(",%d,%s", nb(f), empty_read(f));
  raise(SIGUSR1);
  struct signalfd_siginfo si;
  ssize_t n = read(f, &si, sizeof si);
  printf(",%zd,%u", n, n == sizeof si ? si.ssi_signo : 0);
  fcntl(f, F_SETFL, 0);
  printf(",%d\n", nb(f));
  return 0;
}
