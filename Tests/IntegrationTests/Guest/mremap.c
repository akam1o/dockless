// mremap: a mapping moved with its contents, grown in place where it can, grown again across the
// areas a growth added (apt's cache does this), shrunk; realloc of a large block (musl uses mremap).
// Also an empty path: ENOENT, as Linux has it.
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>

int main(void) {
  size_t a = 1 << 20;
  char *p = mmap(0, a, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  for (size_t i = 0; i < a; i += 4096) p[i] = (char)(i >> 12);
  char *r = mremap(p, a, 24 << 20, MREMAP_MAYMOVE);
  int kept = r != MAP_FAILED;
  for (size_t i = 0; kept && i < a; i += 4096) if (r[i] != (char)(i >> 12)) kept = 0;
  // room after it: a hole made by unmapping what follows, then growth into it twice, then a move
  char *g = mmap(0, 8 << 20, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  munmap(g + (1 << 20), 7 << 20);
  g[0] = 9;
  int in1 = mremap(g, 1 << 20, 2 << 20, 0) == g, in2 = mremap(g, 2 << 20, 3 << 20, 0) == g;
  g[(3 << 20) - 1] = 1;
  char *gm = mremap(g, 3 << 20, 64 << 20, MREMAP_MAYMOVE);
  int grown = gm != MAP_FAILED && gm[0] == 9 && gm[(3 << 20) - 1] == 1;
  int shrunk = mremap(gm, 64 << 20, 4096, 0) == gm;
  char *b = malloc(8 << 20);
  memset(b, 3, 8 << 20);
  b = realloc(b, 200 << 20);
  // a moved mapping keeps what it held while PROT_NONE, and its protection
  char *n = mmap(0, 1 << 16, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  n[100] = 42;
  mprotect(n, 1 << 16, PROT_NONE);
  char *nm = mremap(n, 1 << 16, 32 << 20, MREMAP_MAYMOVE);
  mprotect(nm, 1 << 16, PROT_READ);
  int none = nm != MAP_FAILED && nm[100] == 42;
  struct stat st;
  int empty = stat("", &st) == -1 && errno == ENOENT;
  printf("move=%d inplace=%d,%d across=%d shrink=%d none=%d realloc=%d empty=%d\n", kept, in1, in2, grown, shrunk, none, b && b[(8 << 20) - 1] == 3, empty);
  return 0;
}
