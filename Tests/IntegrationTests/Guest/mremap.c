// mremap: a mapping moved with its contents, grown in place where it can, grown again across the
// areas a growth added (apt's cache does this), shrunk; realloc of a large block (musl uses mremap).
// Also an empty path: ENOENT, as Linux has it.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

// "shared": mremap of shared mappings, as Linux's. A memfd's mapping grown in place and moved, a second mapping
// of it seeing the writes both ways; MAP_SHARED|MAP_ANONYMOUS shared with a child across fork, grown (the pages
// past the object's size SIGBUS: shmem's i_size) and moved; a shared mapping shrunk; a file's grown past its end
// (SIGBUS there until the file grows); MREMAP_DONTUNMAP on private and shared memory; an old length of 0 (a
// second mapping of the object); the EINVAL and EFAULT cases.
#ifndef MREMAP_DONTUNMAP
#define MREMAP_DONTUNMAP 4
#endif
enum { K = 1024 };
static sigjmp_buf jump;
static volatile int caught;
static void on_fault(int s) { caught = s; siglongjmp(jump, 1); }
static int probe(volatile char *p, int write) {  // 0, or the signal a touch of p raised
  caught = 0;
  if (!sigsetjmp(jump, 1)) {
    if (write) *p = 1;
    else (void)*p;
  }
  return caught;
}
static int mapped(void *p, size_t n) {  // every page of [p, p + n) mapped
  unsigned char v[64];
  return mincore(p, n, v) == 0;
}
// room for n bytes at a 64 KB boundary with nothing after it for after bytes more
static char *room(size_t n, size_t after) {
  char *r = mmap(NULL, n + after + 64 * K, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  char *at = (char *)(((unsigned long)r + 64 * K - 1) & ~(64ul * K - 1));
  munmap(r, n + after + 64 * K);
  return at;
}
static long err(void *p) { return p == MAP_FAILED ? -errno : 0; }

static int shared(void) {
  struct sigaction sa = {.sa_handler = on_fault};
  sigaction(SIGBUS, &sa, NULL);
  sigaction(SIGSEGV, &sa, NULL);
  // a memfd's mapping grown in place, then moved, a second mapping of it seeing the writes
  int fd = syscall(SYS_memfd_create, "pool", 0);
  if (fd < 0 || ftruncate(fd, 256 * K)) return 1;
  char *b = mmap(NULL, 256 * K, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  char *a = mmap(room(64 * K, 64 * K), 64 * K, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd, 0);
  a[0] = 1;
  int inplace = mremap(a, 64 * K, 128 * K, 0) == a;
  a[96 * K] = 5;
  b[8 * K] = 6;
  inplace = inplace && b[0] == 1 && b[96 * K] == 5 && a[8 * K] == 6;
  mmap(a + 128 * K, 4 * K, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);  // (no room after it now)
  char *m = mremap(a, 128 * K, 256 * K, MREMAP_MAYMOVE);
  int moved = m != MAP_FAILED && m != a && m[0] == 1 && m[96 * K] == 5 && m[8 * K] == 6;
  if (moved) {
    m[200 * K] = 9;
    b[16 * K] = 11;
    moved = b[200 * K] == 9 && m[16 * K] == 11 && !mapped(a, 4 * K);
  }
  // an old length of 0: a second mapping of the same memory
  char *d = mremap(m, 0, 64 * K, MREMAP_MAYMOVE);
  int dup = d != MAP_FAILED && d != m && d[8 * K] == 6 && mapped(m, 256 * K);
  if (dup) { d[1] = 12; dup = m[1] == 12 && b[1] == 12; munmap(d, 64 * K); }
  // shrunk: the rest unmapped, the part kept still the memfd's
  int shrunk = mremap(m, 256 * K, 32 * K, 0) == m && !mapped(m + 32 * K, 4 * K) && probe(m + 40 * K, 0) == SIGSEGV;
  m[2] = 13;
  shrunk = shrunk && b[2] == 13;
  // MREMAP_DONTUNMAP of a shared mapping: the old range still the memfd's, the same memory as the new one
  char *q = mremap(m, 32 * K, 32 * K, MREMAP_MAYMOVE | MREMAP_DONTUNMAP);
  int dsh = q != MAP_FAILED && q != m && q[8 * K] == 6 && m[8 * K] == 6;
  if (dsh) { q[3] = 14; m[4] = 15; dsh = m[3] == 14 && q[4] == 15 && b[3] == 14; }

  // MAP_SHARED|MAP_ANONYMOUS across fork: the parent's grown (past the object's 64 KB: SIGBUS) and moved
  char *s = mmap(room(64 * K, 64 * K), 64 * K, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
  s[0] = 1;
  int go[2], back[2];
  if (pipe(go) || pipe(back)) return 2;
  pid_t pid = fork();
  if (!pid) {
    char c;
    if (read(go[0], &c, 1) != 1) _exit(1);
    c = s[0] == 2;  // (written through the parent's moved mapping)
    s[4 * K] = 3;
    if (write(back[1], &c, 1) != 1) _exit(1);
    _exit(0);
  }
  int agrow = mremap(s, 64 * K, 128 * K, 0) == s && probe(s + 64 * K, 0) == SIGBUS && probe(s + 4 * K, 1) == 0;
  mmap(s + 128 * K, 4 * K, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
  char *sm = mremap(s, 128 * K, 192 * K, MREMAP_MAYMOVE);
  int afork = sm != MAP_FAILED && sm != s && !mapped(s, 4 * K) && probe(sm + 100 * K, 0) == SIGBUS;
  char c = 0;
  if (sm != MAP_FAILED) sm[0] = 2;
  if (write(go[1], "x", 1) != 1 || read(back[0], &c, 1) != 1) return 3;
  waitpid(pid, NULL, 0);
  afork = afork && c == 1 && sm[4 * K] == 3;

  // a file's mapping grown past the file's end: SIGBUS there, until the file reaches it
  int ff = open("/tmp/mremap-file", O_RDWR | O_CREAT | O_TRUNC, 0600);
  char page[8 * K];
  memset(page, 7, sizeof page);
  if (ff < 0 || write(ff, page, sizeof page) != (ssize_t)sizeof page) return 4;
  char *f = mmap(room(8 * K, 64 * K), 8 * K, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, ff, 0);
  int fgrow = mremap(f, 8 * K, 32 * K, 0) == f && f[4 * K] == 7;
  int fbus = probe(f + 8 * K, 0) == SIGBUS && probe(f + 28 * K, 1) == SIGBUS;
  if (ftruncate(ff, 16 * K)) return 5;
  int fext = probe(f + 12 * K, 0) == 0 && f[12 * K] == 0 && probe(f + 16 * K, 0) == SIGBUS;
  f[9 * K] = 8;
  munmap(f, 32 * K);
  char got = 0;
  fext = fext && pread(ff, &got, 1, 9 * K) == 1 && got == 8;
  unlink("/tmp/mremap-file");

  // MREMAP_DONTUNMAP of private anonymous memory: the pages moved, the old range mapped and zero
  char *p = mmap(NULL, 64 * K, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  for (int i = 0; i < 64 * K; i += 4 * K) p[i] = (char)(i / (4 * K) + 1);
  char *pm = mremap(p, 64 * K, 64 * K, MREMAP_MAYMOVE | MREMAP_DONTUNMAP);
  int dpriv = pm != MAP_FAILED && pm != p && mapped(p, 64 * K);
  for (int i = 0; dpriv && i < 64 * K; i += 4 * K) dpriv = pm[i] == (char)(i / (4 * K) + 1) && p[i] == 0;

  // the EINVAL and EFAULT cases
  char *x = mmap(room(64 * K, 64 * K), 64 * K, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
  long e1 = err(mremap(x, 16 * K, 16 * K, MREMAP_DONTUNMAP));                                   // without MAYMOVE
  long e2 = err(mremap(x, 16 * K, 32 * K, MREMAP_MAYMOVE | MREMAP_DONTUNMAP));                  // resized
  long e3 = err(mremap(x, 16 * K, 16 * K, MREMAP_FIXED, x + 32 * K));                           // FIXED without MAYMOVE
  long e4 = err(mremap(x, 16 * K, 16 * K, MREMAP_MAYMOVE | MREMAP_FIXED, x + 8 * K));           // overlapping
  // the hint overlapping (musl's mremap passes new_address only with MREMAP_FIXED)
  long e5 = err((void *)syscall(SYS_mremap, x, 16 * K, 16 * K, MREMAP_MAYMOVE | MREMAP_DONTUNMAP, x + 8 * K));
  long e6 = err(mremap(x, 16 * K, 16 * K, 8));                                                  // no such flag
  long e7 = err(mremap(x + 1, 4 * K, 8 * K, MREMAP_MAYMOVE));                                   // unaligned
  long e8 = err(mremap(x, 16 * K, 0, MREMAP_MAYMOVE));                                          // new length 0
  long e9 = err(mremap(x, 0, 16 * K, MREMAP_MAYMOVE));                                          // 0 of a private one
  long e10 = err(mremap(x, 128 * K, 256 * K, MREMAP_MAYMOVE));                                  // past its end
  char *vdso = (char *)getauxval(AT_SYSINFO_EHDR);
  long v1 = vdso ? err(mremap(vdso, 4 * K, 4 * K, MREMAP_MAYMOVE | MREMAP_DONTUNMAP)) : 0;
  long v2 = vdso ? err(mremap(vdso, 4 * K, 64 * K, MREMAP_MAYMOVE)) : 0;
  printf("memfd=%d,%d dup=%d shrink=%d dontunmap-shared=%d anon=%d,%d file=%d,%d,%d dontunmap-private=%d "
         "errors=%ld,%ld,%ld,%ld,%ld,%ld,%ld,%ld,%ld,%ld vdso=%ld,%ld\n",
         inplace, moved, dup, shrunk, dsh, agrow, afork, fgrow, fbus, fext, dpriv, e1, e2, e3, e4, e5, e6, e7, e8, e9, e10, v1, v2);
  return 0;
}

int main(int argc, char **argv) {
  if (argc > 1 && !strcmp(argv[1], "shared")) return shared();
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
