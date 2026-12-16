// A blocked splice must leave its input in the pipe on EINTR. On a
// size-limited mount it can move only the bytes that fit in the file.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <unistd.h>

static void on(int s) { (void)s; }
static int move(int in, int out, long long *off) {
  return syscall(SYS_splice, in, NULL, out, off, 6, 0);
}
int main(void) {
  int in[2], out[2];
  if (pipe(in) || pipe2(out, O_NONBLOCK) || write(in[1], "abcdef", 6) != 6) return 1;
  close(in[1]);
  char buf[4096] = {0};
  while (write(out[1], buf, sizeof buf) > 0) {}
  while (write(out[1], buf, 1) > 0) {}
  if (errno != EAGAIN || fcntl(out[1], F_SETFL, 0)) return 2;
  struct sigaction sa = {.sa_handler = on};
  if (sigaction(SIGALRM, &sa, NULL)) return 3;
  struct itimerval timer = {{0, 20000}, {0, 20000}}, stop = {0};
  if (setitimer(ITIMER_REAL, &timer, NULL)) return 4;
  int r = move(in[0], out[1], NULL), e = errno;
  setitimer(ITIMER_REAL, &stop, NULL);
  if (r != -1 || e != EINTR) return 5;
  int file = open("/limited/file", O_CREAT | O_TRUNC | O_RDWR, 0600);
  if (file < 0) { perror("open"); return 6; }
  long long off = 1;
  int n = move(in[0], file, &off);
  if (n != 3 || off != 4 || pread(file, buf, 4, 0) != 4 || memcmp(buf, "\0abc", 4)) return 7;
  r = move(in[0], file, &off);
  if (r != -1 || errno != ENOSPC || off != 4) return 8;
  if (read(in[0], buf, 6) != 3 || memcmp(buf, "def", 3)) return 9;
  if (move(in[0], out[1], NULL) != 0) return 10;
  puts("splice ok");
  return 0;
}
