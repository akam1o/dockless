// Both outcomes of every short and near backward Jcc, including parity.
#define _GNU_SOURCE
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

static volatile sig_atomic_t done;
static void stop(int sig) { done = sig; }

int main(void) {
  unsigned char *p = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (p == MAP_FAILED) return 1;
  for (int i = 0; i < 32; ++i) {
    unsigned char *q = p + i * 32;
    // Taken target: return 1. Entry at +6: cmp edi,esi. Fall through: return 0.
    memcpy(q, "\xb8\x01\0\0\0\xc3\x39\xf7", 8);
    if (i < 16) {
      q[8] = 0x70 + i;
      q[9] = -10;
      q += 10;
    } else {
      q[8] = 0x0f;
      q[9] = 0x80 + (i & 15);
      memcpy(q + 10, "\xf2\xff\xff\xff", 4);
      q += 14;
    }
    memcpy(q, "\x31\xc0\xc3", 3);
  }
  if (mprotect(p, 4096, PROT_READ | PROT_EXEC)) return 2;
  const unsigned values[] = {0, 1, 3, 0x7fffffff, 0x80000000, 0xffffffff};
  for (int i = 0; i < 32; ++i) {
    int (*jump)(unsigned, unsigned) = (void *)(p + i * 32 + 6);
    int outcomes = 0;
    for (int a = 0; a < 6; ++a) for (int b = 0; b < 6; ++b) {
      unsigned x = values[a], y = values[b], d = x - y;
      int flags[] = {((x ^ y) & (x ^ d)) >> 31, x < y, x == y, x <= y, d >> 31,
                     !__builtin_parity(d & 255), (int)x < (int)y, (int)x <= (int)y};
      int expected = flags[(i & 15) >> 1] ^ (i & 1);
      if (jump(x, y) != expected) return 10 + i;
      outcomes |= 1 << expected;
    }
    if (outcomes != 3) return 42;
  }
  // A signal handler must run and return to a linked conditional loop.
  signal(SIGALRM, stop);
  ualarm(20000, 0);
  __asm__ volatile("1: cmpl $0, %0; je 1b" : : "m"(done) : "cc", "memory");
  if (done != SIGALRM) return 43;
  puts("ok");
}
