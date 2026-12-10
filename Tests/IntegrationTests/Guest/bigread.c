// One read and one pread of a whole large file into a buffer nothing touched yet, as Linux does them (up
// to 0x7ffff000 bytes a call): each 8-byte word of the file is its own index.
//   bigread -make FILE MB   the file written, a megabyte a write
//   bigread FILE            "read N pread N ok", or what failed
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

static int check(const uint64_t *w, size_t n) {
  for (size_t i = 0; i < n / 8; i++) if (w[i] != i) { printf("word %zu is %llu\n", i, (unsigned long long)w[i]); return 1; }
  return 0;
}

int main(int argc, char **argv) {
  if (argc == 4 && !strcmp(argv[1], "-make")) {
    int fd = open(argv[2], O_CREAT | O_TRUNC | O_WRONLY, 0644);
    uint64_t w[131072];  // 1 MB
    for (uint64_t mb = 0; mb < (uint64_t)atoi(argv[3]); mb++) {
      for (uint64_t i = 0; i < 131072; i++) w[i] = mb * 131072 + i;
      if (write(fd, w, sizeof w) != (ssize_t)sizeof w) { printf("write: %s\n", strerror(errno)); return 1; }
    }
    return close(fd);
  }
  int fd = open(argv[1], O_RDONLY);
  struct stat st;
  if (fd < 0 || fstat(fd, &st)) { printf("open: %s\n", strerror(errno)); return 1; }
  size_t n = (size_t)st.st_size;
  // fresh pages each time: mmap'd, not malloc'd (which might hand back what the first read touched)
  uint64_t *a = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  uint64_t *b = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  ssize_t r1 = read(fd, a, n);
  if (r1 != (ssize_t)n) { printf("read %zd of %zu: %s\n", r1, n, r1 < 0 ? strerror(errno) : "short"); return 1; }
  ssize_t r2 = pread(fd, b, n, 0);
  if (r2 != (ssize_t)n) { printf("pread %zd of %zu: %s\n", r2, n, r2 < 0 ? strerror(errno) : "short"); return 1; }
  if (check(a, n) || check(b, n)) return 1;
  printf("read %zd pread %zd ok\n", r1, r2);
  return 0;
}
