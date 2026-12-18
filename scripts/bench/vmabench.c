// An address space with many areas, changed from several threads the way a W^X JIT changes it (CoreCLR's
// W^X mode maps and protects on every method it compiles): the engine's area list and its index under
// mm->lock. Build for linux-musl (aarch64 or x86_64) and run it in a container; scripts/bench/vma.sh does both.
//   vmabench [threads] [areas] [ops per thread]
// First `areas` pages are mapped and every other one made read-only, so they stay separate areas. Then each
// thread, over pages of its own spread through the address space, repeats: map a page read-write at a free
// address (mmap without a hint: the engine's gap search), write it, make it read-execute, flip a page
// of its own back to read-write and to read-execute again (a method rewritten), and unmap the oldest page
// it mapped. Prints the wall time and the area count before and after (/proc/self/maps).
#define _GNU_SOURCE
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

enum { PG = 4096, RING = 64 };

static int threads = 8, areas = 17000, ops = 2000;
static uint8_t *field;

static double now(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return ts.tv_sec + ts.tv_nsec / 1e9;
}

static int count_areas(void) {
  FILE *f = fopen("/proc/self/maps", "r");
  if (!f) return -1;
  int n = 0, c;
  while ((c = getc(f)) != EOF) n += c == '\n';
  fclose(f);
  return n;
}

static void die(const char *what) {
  perror(what);
  exit(1);
}

static void *worker(void *arg) {
  int id = (int)(intptr_t)arg;
  uint8_t *ring[RING] = {0};
  uint32_t r = 2463534242u + id;
  for (int i = 0; i < ops; i++) {
    uint8_t *p = mmap(NULL, PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) die("mmap");
    p[0] = (uint8_t)i;
    if (mprotect(p, PG, PROT_READ | PROT_EXEC)) die("mprotect rx");
    if (ring[i % RING] && munmap(ring[i % RING], PG)) die("munmap");
    ring[i % RING] = p;
    // a page of the field: this thread's share, every other page is already its own area
    r ^= r << 13, r ^= r >> 17, r ^= r << 5;
    size_t k = ((r % (areas / 2 / threads)) * threads + id) * 2;
    uint8_t *q = field + k * PG;
    if (mprotect(q, PG, PROT_READ | PROT_WRITE)) die("mprotect rw");
    q[1] = (uint8_t)i;
    if (mprotect(q, PG, PROT_READ | PROT_EXEC)) die("mprotect rx");
  }
  for (int i = 0; i < RING; i++) if (ring[i]) munmap(ring[i], PG);
  return NULL;
}

int main(int argc, char **argv) {
  if (argc > 1) threads = atoi(argv[1]);
  if (argc > 2) areas = atoi(argv[2]);
  if (argc > 3) ops = atoi(argv[3]);
  if (threads < 1 || areas < 2 * threads || ops < 1) return 2;
  double t0 = now();
  field = mmap(NULL, (size_t)areas * PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (field == MAP_FAILED) die("mmap field");
  for (int k = 1; k < areas; k += 2)
    if (mprotect(field + (size_t)k * PG, PG, PROT_READ)) die("mprotect field");
  double t1 = now();
  int before = count_areas();
  pthread_t th[256];
  if (threads > 256) threads = 256;
  for (int i = 0; i < threads; i++) pthread_create(&th[i], NULL, worker, (void *)(intptr_t)i);
  for (int i = 0; i < threads; i++) pthread_join(th[i], NULL);
  double t2 = now();
  printf("areas %d -> %d; setup %.3f s; churn %.3f s (%d threads x %d ops, %.1f us/op)\n", before, count_areas(), t1 - t0,
         t2 - t1, threads, ops, (t2 - t1) * 1e6 / ((double)threads * ops));
  return 0;
}
