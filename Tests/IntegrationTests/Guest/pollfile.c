// poll on a regular file (an image's, open to read: no host fd behind it) opened 100 times, and a pipe
// nothing is written to, with no timeout: every open of the file is ready at once, as Linux has a
// regular file, and the pipe is not. Then the file asked for nothing, with the pipe, for 200 ms: nothing
// is ready, and poll waits out the time.
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>
#define N 100
int main(int argc, char **argv) {
  struct pollfd fds[N + 2];
  int p[2];
  if (pipe(p)) { perror("pipe"); return 1; }
  fds[0] = (struct pollfd){-1, POLLIN, 0};
  for (int i = 0; i < N; i++) {
    int f = open(argc > 1 ? argv[1] : "/etc/os-release", O_RDONLY);
    if (f < 0) { perror("open"); return 1; }
    fds[1 + i] = (struct pollfd){f, POLLIN, 0};
  }
  fds[N + 1] = (struct pollfd){p[0], POLLIN, 0};
  int n = poll(fds, N + 2, -1), ready = 0;
  for (int i = 0; i < N; i++) ready += (fds[1 + i].revents & POLLIN) != 0;
  printf("%d %d %s\n", n, ready, fds[N + 1].revents ? "pipe-ready" : "pipe-not");
  struct pollfd two[2] = {{fds[1].fd, 0, 0}, {p[0], POLLIN, 0}};
  struct timespec a, b;
  clock_gettime(CLOCK_MONOTONIC, &a);
  n = poll(two, 2, 200);
  clock_gettime(CLOCK_MONOTONIC, &b);
  long ms = (b.tv_sec - a.tv_sec) * 1000 + (b.tv_nsec - a.tv_nsec) / 1000000;
  printf("%d %s\n", n, ms >= 150 ? "waited" : "did-not-wait");
  return 0;
}
