// links in a directory (DIR), named with a trailing slash: rmdir of one to a directory (DIR/tl to DIR/td)
// is ENOTDIR, the directory it names left as it is; mkdir and an exclusive open through a dangling one
// (DIR/dl to DIR/none) are EEXIST and EISDIR, nothing made where it points; an O_CREAT open of "x/" below
// a missing directory, ENOENT; of "file/" or "loop/", EISDIR (the last entry not looked at); below a file,
// ENOTDIR; a file renamed to "x/" ENOTDIR, a directory renamed so, done
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
static const char *err(int r) { return r < 0 ? strerror(errno) : "done"; }
int main(int c, char **v) {
  char td[256], tl[256], dl[256], none[256], p[256];
  struct stat st;
  if (c < 2) return 2;
  snprintf(td, sizeof td, "%s/td", v[1]);
  snprintf(tl, sizeof tl, "%s/tl", v[1]);
  snprintf(dl, sizeof dl, "%s/dl", v[1]);
  snprintf(none, sizeof none, "%s/none", v[1]);
  if (mkdir(td, 0755) || symlink("td", tl) || symlink("none", dl)) { printf("setup: %s\n", strerror(errno)); return 1; }
  snprintf(p, sizeof p, "%s/", tl);
  printf("rmdir %s\n", err(rmdir(p)));
  printf("%s\n", stat(td, &st) ? "target-gone" : "target-kept");
  snprintf(p, sizeof p, "%s/", dl);
  printf("mkdir %s\n", err(mkdir(p, 0755)));
  printf("open %s\n", err(open(p, O_CREAT | O_EXCL | O_WRONLY, 0644)));
  printf("%s\n", lstat(none, &st) ? "none-made" : "made");
  snprintf(p, sizeof p, "%s/missing/child/", v[1]);
  printf("open-missing %s\n", err(open(p, O_CREAT | O_WRONLY, 0644)));
  char f[256], lp[256];
  snprintf(f, sizeof f, "%s/f", v[1]);
  snprintf(lp, sizeof lp, "%s/lp", v[1]);
  close(open(f, O_CREAT | O_WRONLY, 0644));
  symlink("lp", lp);
  snprintf(p, sizeof p, "%s/", f);
  printf("open-file %s\n", err(open(p, O_CREAT | O_WRONLY, 0644)));
  snprintf(p, sizeof p, "%s/", lp);
  printf("open-loop %s\n", err(open(p, O_CREAT | O_WRONLY, 0644)));
  snprintf(p, sizeof p, "%s/x/", f);
  printf("open-below-file %s\n", err(open(p, O_CREAT | O_WRONLY, 0644)));
  char rd[256], to[256];
  snprintf(to, sizeof to, "%s/fnew/", v[1]);
  printf("rename-file %s\n", err(rename(f, to)));
  snprintf(rd, sizeof rd, "%s/rd", v[1]);
  snprintf(to, sizeof to, "%s/rd2/", v[1]);
  mkdir(rd, 0755);
  printf("rename-dir %s\n", err(rename(rd, to)));
  return 0;
}
