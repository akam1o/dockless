#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/uio.h>
int main(void) {
  const char name[] = "roundtrip.txt";
  int fd = openat(AT_FDCWD, name, O_CREAT | O_TRUNC | O_RDWR, 0600);
  char buf[64] = {0};
  struct iovec w[] = {{"one", 3}, {" two", 4}}, r[] = {{buf, 3}, {buf + 3, 4}};
  struct stat a, b;
  if (fd < 0 || writev(fd, w, 2) != 7 || write(fd, " three", 6) != 6)
    return 1;
  if (fstat(fd, &a) || fstatat(AT_FDCWD, name, &b, 0) || a.st_size != 13 || b.st_size != 13)
    return 2;
  if (lseek(fd, 0, SEEK_SET) || readv(fd, r, 2) != 7 || read(fd, buf + 7, 6) != 6 || close(fd))
    return 3;
  if (strcmp(buf, "one two three"))
    return 4;
  printf("%s (%lld bytes)\n", buf, (long long)b.st_size);
}
