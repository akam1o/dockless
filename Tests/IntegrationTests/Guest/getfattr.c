// getfattr: a file's extended attributes as attr's getfattr -d prints them (the Alpine root has no attr
// package): "# file: PATH", then name="value" for each name listxattr gives, bytes outside printable ASCII
// as \ooo. -n NAME: that one only (asked for by name, as one listxattr leaves out may be); -h: the link's
// own (lgetxattr, llistxattr); -f: through an open fd (fgetxattr, flistxattr); -p: the same, the fd O_PATH;
// -d: by its /dev/fd/N path; -u UID: the ids UID's after the file is opened.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/xattr.h>
#include <unistd.h>

static int nofollow, byfd, fd = -1;
static const char *path, *shown;

static ssize_t get(const char *name, char *v, size_t n) {
  return byfd ? fgetxattr(fd, name, v, n) : nofollow ? lgetxattr(path, name, v, n) : getxattr(path, name, v, n);
}
static ssize_t list(char *v, size_t n) { return byfd ? flistxattr(fd, v, n) : nofollow ? llistxattr(path, v, n) : listxattr(path, v, n); }

static int show(const char *name) {
  static char v[65536];
  ssize_t want = get(name, NULL, 0), n = get(name, v, sizeof v);
  if (n < 0 || want != n) {
    fprintf(stderr, "%s: %s: %s\n", shown, name, n < 0 ? strerror(errno) : "size changed");
    return 1;
  }
  printf("%s=\"", name);
  for (ssize_t i = 0; i < n; i++) {
    unsigned char c = (unsigned char)v[i];
    if (c >= 0x20 && c < 0x7f && c != '"' && c != '\\') putchar(c);
    else printf("\\%03o", c);
  }
  printf("\"\n");
  return 0;
}

int main(int argc, char **argv) {
  const char *only = NULL;
  int c, opath = 0, devfd = 0, uid = -1;
  while ((c = getopt(argc, argv, "hfpdn:u:")) != -1) {
    if (c == 'h') nofollow = 1;
    else if (c == 'f') byfd = 1;
    else if (c == 'p') byfd = opath = 1;
    else if (c == 'd') devfd = 1;
    else if (c == 'n') only = optarg;
    else if (c == 'u') uid = atoi(optarg);
    else return 2;
  }
  if (optind != argc - 1) { fprintf(stderr, "usage: getfattr [-h] [-f|-p|-d] [-u uid] [-n name] file\n"); return 2; }
  path = shown = argv[optind];
  if ((byfd || devfd) && (fd = open(path, opath ? O_PATH : O_RDONLY)) < 0) { perror(path); return 1; }
  static char dev[32];
  if (devfd) { snprintf(dev, sizeof dev, "/dev/fd/%d", fd); path = dev; }
  if (uid >= 0 && (setgid(uid) || setuid(uid))) { perror("setuid"); return 1; }
  printf("# file: %s\n", shown);
  if (only) return show(only);
  static char names[65536];
  ssize_t want = list(NULL, 0), n = list(names, sizeof names);
  if (n < 0 || want != n) { fprintf(stderr, "%s: %s\n", shown, n < 0 ? strerror(errno) : "size changed"); return 1; }
  int bad = 0;
  for (char *p = names; p < names + n; p += strlen(p) + 1) bad |= show(p);
  return bad;
}
