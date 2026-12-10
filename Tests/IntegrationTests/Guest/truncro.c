// truncro: open a path O_RDONLY|O_TRUNC (Linux truncates a file it may write; a FIFO ignores it),
// nonblocking, say whether the descriptor is read-only and the file's size after
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <stdio.h>
#include <sys/stat.h>

int main(int argc, char **argv) {
  int create = argc > 2 && argv[2][0] == 'c';  // ("create": made by this open, mode 0400)
  int fd = argc > 1 ? open(argv[1], O_RDONLY | O_TRUNC | O_NONBLOCK | (create ? O_CREAT : 0), 0400) : -1;
  struct stat st;
  if (fd < 0 || fstat(fd, &st)) { printf("%s\n", strerror(errno)); return 1; }
  printf("%s %lld\n", (fcntl(fd, F_GETFL) & O_ACCMODE) == O_RDONLY ? "ro" : "rw", (long long)st.st_size);
  return 0;
}
