// a link to a directory in a mount (DIR/tl to DIR/td), removed with a trailing slash: rmdir is ENOTDIR,
// and the directory the link names stays
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
int main(int c, char **v) {
  char td[256], tl[256], tls[256];
  struct stat st;
  if (c < 2) return 2;
  snprintf(td, sizeof td, "%s/td", v[1]);
  snprintf(tl, sizeof tl, "%s/tl", v[1]);
  snprintf(tls, sizeof tls, "%s/tl/", v[1]);
  if (mkdir(td, 0755) || symlink("td", tl)) { printf("setup: %s\n", strerror(errno)); return 1; }
  int r = rmdir(tls);
  printf("rmdir %s\n", r ? strerror(errno) : "removed");
  printf("%s\n", stat(td, &st) ? "target-gone" : "target-kept");
  return 0;
}
