// what a MAP_SHARED mapping wrote, not yet synced, seen by a later MAP_PRIVATE mapping of the same file
// (Weston writes its dma-buf format table into a memfd so and hands it to Xwayland, which maps it private)
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdio.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

enum { SIZE = 9 * 4096 + 100 };

static void fill(unsigned char *p, size_t n, int seed) {
  for (size_t k = 0; k < n; k++) p[k] = (unsigned char)(k * 7 + seed) | 1;
}

// bytes of a private mapping of fd at off (n of them) that differ from what fill(seed) wrote there
static int differ(int fd, off_t off, size_t n, int seed) {
  unsigned char *p = mmap(NULL, n, PROT_READ, MAP_PRIVATE, fd, off);
  if (p == MAP_FAILED) return -1;
  int bad = 0;
  for (size_t k = 0; k < n; k++) bad += p[k] != ((unsigned char)((k + off) * 7 + seed) | 1);
  munmap(p, n);
  return bad;
}

int main(void) {
  // a memfd written through a shared mapping, a forked child mapping it private
  int fd = memfd_create("sharedpriv", 0);
  if (fd < 0 || ftruncate(fd, SIZE)) return 1;
  unsigned char *s = mmap(NULL, SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  if (s == MAP_FAILED) return 2;
  fill(s, SIZE, 3);
  int pfd[2];
  if (pipe(pfd)) return 3;
  pid_t pid = fork();
  if (!pid) {
    int bad = differ(fd, 0, SIZE, 3);
    if (write(pfd[1], &bad, sizeof bad) != sizeof bad) _exit(1);
    _exit(0);
  }
  int child = -1;
  if (read(pfd[0], &child, sizeof child) != sizeof child) return 4;
  waitpid(pid, NULL, 0);

  // a file: the same process, from the start and from a page in (another phase of the object's chunks)
  int ffd = open("/tmp/sharedpriv", O_RDWR | O_CREAT | O_TRUNC, 0600);
  if (ffd < 0 || ftruncate(ffd, SIZE)) return 5;
  unsigned char *fs = mmap(NULL, SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, ffd, 0);
  if (fs == MAP_FAILED) return 6;
  // a private mapping made before the write, its pages untouched: they see it too (those of a 16 KB chunk
  // not faulted in: dockless faults in whole chunks, a page copied with its chunk's)
  unsigned char *early = mmap(NULL, SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE, ffd, 0);
  if (early == MAP_FAILED) return 7;
  early[0] = 'p';  // (its first page copied now: later shared writes are not its)
  fill(fs, SIZE, 5);
  int file = differ(ffd, 0, SIZE, 5), offset = differ(ffd, 4096, SIZE - 4096, 5);
  int untouched = early[8 * 4096] == fs[8 * 4096] && early[SIZE - 1] == fs[SIZE - 1];
  int copied = early[0] == 'p' && early[1] == 0;

  printf("memfd %d file %d offset %d untouched %d copied %d\n", child, file, offset, untouched, copied);
  unlink("/tmp/sharedpriv");
  return 0;
}
