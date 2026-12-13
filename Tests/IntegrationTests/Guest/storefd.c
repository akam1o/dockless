// a store's file by descriptor, after its last name goes or in another container
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>

int main(int argc, char **argv) {
  int fd;
  if (argc > 1) fd = open(argv[1], O_RDONLY);
  else {
    fd = open("/tmp/f", O_CREAT | O_WRONLY, 0644);
    if (fd < 0 || unlink("/tmp/f") || write(fd, "hello", 5) != 5) return 1;
  }
  struct stat s, a;
  struct statx x;
  if (fstat(fd, &s) || fstatat(fd, "", &a, AT_EMPTY_PATH) || statx(fd, "", AT_EMPTY_PATH, STATX_BASIC_STATS, &x)) return 2;
  if (a.st_size != s.st_size || a.st_ino != s.st_ino || x.stx_size != s.st_size || x.stx_ino != s.st_ino || x.stx_nlink != s.st_nlink) return 3;
  if (argc > 1) printf("%u:%u\n", s.st_uid, s.st_gid);
  else printf("%lld %u\n", (long long)s.st_size, (unsigned)s.st_nlink);
  return 0;
}
