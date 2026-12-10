// /proc/self/fd/N opened: what Linux opens for each kind of descriptor (one line each, Docker's compared).
// A file anew (its own offset), a directory anew (its own place in the listing), a pipe's end the same pipe,
// a socket ENXIO; a removed file, and a memfd, anew still
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

static int reopen(int fd, int flags) {
  char p[64];
  snprintf(p, sizeof p, "/proc/self/fd/%d", fd);
  return open(p, flags);
}
static const char *e(int r) { return r < 0 ? strerror(errno) : "ok"; }

int main(void) {
  setvbuf(stdout, NULL, _IONBF, 0);
  // a file: its own offset
  int f = open("/tmp/reopen-f", O_RDWR | O_CREAT | O_TRUNC, 0644);
  write(f, "abcdef", 6);
  int g = reopen(f, O_RDONLY);
  char b[8] = {0};
  read(g, b, 2);
  printf("file %s read=%s f-at=%ld\n", e(g), b, (long)lseek(f, 0, SEEK_CUR));
  close(g);
  // removed: still the file, its own offset
  unlink("/tmp/reopen-f");
  g = reopen(f, O_RDONLY);
  memset(b, 0, sizeof b);
  ssize_t n = g >= 0 ? read(g, b, 2) : -1;
  printf("removed %s read=%s f-at=%ld\n", e(g), n > 0 ? b : "-", (long)lseek(f, 0, SEEK_CUR));
  if (g >= 0) close(g);
  close(f);
  // a memfd
  int m = memfd_create("x", 0);
  write(m, "memfd!", 6);
  g = reopen(m, O_RDONLY);
  memset(b, 0, sizeof b);
  n = g >= 0 ? read(g, b, 6) : -1;
  printf("memfd %s read=%s m-at=%ld\n", e(g), n > 0 ? b : "-", (long)lseek(m, 0, SEEK_CUR));
  if (g >= 0) close(g);
  // a directory: its own place
  mkdir("/tmp/reopen-d", 0755);
  for (int i = 0; i < 3; i++) { char p[64]; snprintf(p, sizeof p, "/tmp/reopen-d/%d", i); close(open(p, O_CREAT | O_WRONLY, 0644)); }
  int d = open("/tmp/reopen-d", O_RDONLY | O_DIRECTORY);
  DIR *dd = fdopendir(d);
  int seen = 0;
  while (readdir(dd)) seen++;
  int d2 = reopen(d, O_RDONLY | O_DIRECTORY);
  DIR *d2d = d2 >= 0 ? fdopendir(d2) : NULL;
  int seen2 = 0;
  while (d2d && readdir(d2d)) seen2++;
  printf("dir %s first=%d again=%d\n", e(d2), seen, seen2);
  // a pipe: the same pipe
  int p[2];
  pipe(p);
  int w = reopen(p[1], O_WRONLY);
  write(w, "pp", 2);
  memset(b, 0, sizeof b);
  read(p[0], b, 2);
  printf("pipe %s read=%s\n", e(w), b);
  // a socket: ENXIO
  int s[2];
  socketpair(AF_UNIX, SOCK_STREAM, 0, s);
  int so = reopen(s[0], O_RDWR);
  printf("socket %s\n", e(so));
  return 0;
}
