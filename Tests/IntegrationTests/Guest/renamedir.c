// an image's directory (DIR) and a file in it (DIR/NAME) open, then the directory renamed (to TO): a lookup
// from its descriptor still finds NAME, and /proc/self/fd says where both are now, as Linux's
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
static void where(int fd) {
  char l[64], b[4096];
  snprintf(l, sizeof l, "/proc/self/fd/%d", fd);
  ssize_t n = readlink(l, b, sizeof b - 1);
  b[n > 0 ? n : 0] = 0;
  printf("%s\n", b);
}
int main(int c, char **v) {
  char f[4096];
  if (c < 4) return 2;
  snprintf(f, sizeof f, "%s/%s", v[1], v[2]);
  int d = open(v[1], O_RDONLY | O_DIRECTORY), h = open(f, O_RDONLY);
  if (d < 0 || h < 0) { perror("open"); return 1; }
  if (rename(v[1], v[3])) { perror("rename"); return 1; }
  printf("%s\n", faccessat(d, v[2], F_OK, 0) ? "missing" : "found");
  int g = openat(d, v[2], O_RDONLY);
  char b[16];
  printf("%s\n", g >= 0 && read(g, b, sizeof b) > 0 ? "read" : "unread");
  where(d);
  where(h);
  return 0;
}
