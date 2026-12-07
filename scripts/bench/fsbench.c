// File-call costs, as Ruby's require and a test run make them: stat of a deep file, stat and open of
// missing ones (most require candidates miss), open+read+close, a directory listing. The same source
// builds for the Mac (PREFIX: the rootfs, so both read the same files) to compare against.
#include <dirent.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#ifndef PREFIX
#define PREFIX ""
#endif
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec * 1e-9; }
#define N 20000
#define RUN(name, body) do { double t0 = now(); for (int i = 0; i < N; i++) { body; } printf("%-22s %6.2f us\n", name, (now() - t0) / N * 1e6); } while (0)
int main(void) {
  const char *deep = PREFIX "/usr/share/apk/keys/aarch64/alpine-devel@lists.alpinelinux.org-616ae350.rsa.pub";
  const char *miss = PREFIX "/usr/lib/ruby/3.4.0/aarch64-linux/no_such_file.rb";
  const char *dir = PREFIX "/usr/bin";
  struct stat st;
  char buf[256];
  DIR *probe = opendir(dir);
  if (stat(deep, &st) || !probe || stat(miss, &st) == 0) { fprintf(stderr, "fsbench: needs an Alpine root (%s, %s; and no %s)\n", deep, dir, miss); return 1; }
  closedir(probe);
  RUN("stat deep", stat(deep, &st));
  RUN("lstat deep", lstat(deep, &st));
  RUN("stat missing", stat(miss, &st));
  RUN("open missing", open(miss, O_RDONLY));
  RUN("open+read+close", { int fd = open(deep, O_RDONLY); read(fd, buf, sizeof buf); close(fd); });
  int fd = open(deep, O_RDONLY);
  RUN("fstat", fstat(fd, &st));
  close(fd);
  double t0 = now();
  for (int i = 0; i < 500; i++) { DIR *d = opendir(dir); while (readdir(d)) {} closedir(d); }
  printf("%-22s %6.2f us\n", "opendir+readdir all", (now() - t0) / 500 * 1e6);
  return 0;
}
