// An x86-64 (or i386) JIT-like load for the translator: threads write small functions into W^X memory (written
// read-write, then made read-execute), call them through pointers and rewrite them. Build for
// x86_64-linux-musl and run it in a container; scripts/bench/jit.sh does both.
//   jitbench [threads] [shared functions] [private functions] [rounds] [calls] [rwx]
// Each thread calls every shared function (the same code in all threads, as a runtime's JIT output)
// and its own private ones, in a scrambled order, `calls` times over; each round it rewrites its
// private functions (new constants, so new translations) after flipping them back to read-write.
// With "rwx" the private functions stay writable and executable and are rewritten in place.
#define _GNU_SOURCE
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>

typedef uint32_t (*fn)(uint32_t);
enum { SLOT = 64 };  // bytes per function: at most 4 + 7 * 5 + 5 + 1

static int threads = 8, shared_n = 32768, private_n = 4096, rounds = 8, calls = 4, rwx;
static uint8_t *shared_code;
static uint32_t *shared_expect;

static double now(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return ts.tv_sec + ts.tv_nsec / 1e9;
}

// mov eax, edi (i386: mov eax, [esp+4]); (add eax, imm32) x n; xor eax, imm32; ret
static uint32_t emit(uint8_t *p, uint32_t seed) {
  uint32_t k = seed * 2654435761u, expect_add = 0;
  int n = 1 + (int)(k % 7);
#ifdef __i386__
  *p++ = 0x8b, *p++ = 0x44, *p++ = 0x24, *p++ = 0x04;
#else
  *p++ = 0x89, *p++ = 0xf8;
#endif
  for (int i = 0; i < n; i++) {
    uint32_t imm = k + i * 40503u;
    *p++ = 0x05;
    memcpy(p, &imm, 4), p += 4;
    expect_add += imm;
  }
  *p++ = 0x35;
  memcpy(p, &seed, 4), p += 4;
  *p = 0xc3;
  return expect_add;
}
static uint32_t expected(uint32_t add, uint32_t seed, uint32_t x) { return (x + add) ^ seed; }

static uint8_t *code_alloc(size_t n, int prot) {
  void *p = mmap(NULL, n * SLOT, prot, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (p == MAP_FAILED) perror("mmap"), exit(1);
  return p;
}

struct worker {
  int id;
  double gen, run;
  long bad;
};

static void *work(void *arg) {
  struct worker *w = arg;
  uint8_t *code = code_alloc(private_n, PROT_READ | PROT_WRITE | (rwx ? PROT_EXEC : 0));
  uint32_t *add = calloc(private_n, sizeof *add);
  uint32_t total = shared_n + private_n, step = 7919;  // a prime: a scrambled walk over every function
  for (int r = 0; r < rounds; r++) {
    double t0 = now();
    if (r && !rwx) mprotect(code, (size_t)private_n * SLOT, PROT_READ | PROT_WRITE);
    for (int i = 0; i < private_n; i++) add[i] = emit(code + (size_t)i * SLOT, (uint32_t)(w->id << 24 | r << 16 | i) + 1);
    if (!rwx) mprotect(code, (size_t)private_n * SLOT, PROT_READ | PROT_EXEC);
    double t1 = now();
    uint32_t at = (uint32_t)w->id * 977;
    for (int c = 0; c < calls; c++) {
      for (uint32_t k = 0; k < total; k++) {
        at = (at + step) % total;
        uint32_t x = at ^ k, got;
        if (at < (uint32_t)shared_n) {
          got = ((fn)(shared_code + (size_t)at * SLOT))(x);
          if (got != expected(shared_expect[at], at + 1, x)) w->bad++;
        } else {
          uint32_t i = at - shared_n;
          got = ((fn)(code + (size_t)i * SLOT))(x);
          if (got != expected(add[i], (uint32_t)(w->id << 24 | r << 16 | i) + 1, x)) w->bad++;
        }
      }
    }
    w->gen += t1 - t0;
    w->run += now() - t1;
  }
  return NULL;
}

int main(int argc, char **argv) {
  if (argc > 1) threads = atoi(argv[1]);
  if (argc > 2) shared_n = atoi(argv[2]);
  if (argc > 3) private_n = atoi(argv[3]);
  if (argc > 4) rounds = atoi(argv[4]);
  if (argc > 5) calls = atoi(argv[5]);
  if (argc > 6) rwx = !strcmp(argv[6], "rwx");
  double t0 = now();
  shared_code = code_alloc(shared_n, PROT_READ | PROT_WRITE);
  shared_expect = calloc(shared_n, sizeof *shared_expect);
  for (int i = 0; i < shared_n; i++) shared_expect[i] = emit(shared_code + (size_t)i * SLOT, i + 1);
  mprotect(shared_code, (size_t)shared_n * SLOT, PROT_READ | PROT_EXEC);
  pthread_t t[256];
  struct worker w[256] = {0};
  if (threads > 256) threads = 256;
  for (int i = 0; i < threads; i++) w[i].id = i, pthread_create(&t[i], NULL, work, &w[i]);
  long bad = 0;
  double gen = 0, run = 0;
  for (int i = 0; i < threads; i++) {
    pthread_join(t[i], NULL);
    bad += w[i].bad, gen += w[i].gen, run += w[i].run;
  }
  printf("jitbench threads %d shared %d private %d rounds %d calls %d%s: %.3f s (per thread: write %.3f s, run %.3f s)%s\n",
         threads, shared_n, private_n, rounds, calls, rwx ? " rwx" : "", now() - t0, gen / threads, run / threads, bad ? " FAIL" : "");
  return bad != 0;
}
