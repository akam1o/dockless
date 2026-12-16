// An exclusive load of a misaligned address that crosses a 16-byte granule: SIGBUS with BUS_ADRALN and the address, as arm64 Linux gives it
// (an alignment fault, not a page fault retried for ever)
#define _GNU_SOURCE
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>

static sigjmp_buf back;
static volatile int code;
static volatile uintptr_t addr;
static void on(int s, siginfo_t *i, void *u) {
  (void)s; (void)u;
  code = i->si_code; addr = (uintptr_t)i->si_addr;
  siglongjmp(back, 1);
}

int main(void) {
  struct sigaction a = {0};
  a.sa_sigaction = on;
  a.sa_flags = SA_SIGINFO;
  sigaction(SIGBUS, &a, NULL);
  static _Alignas(16) uint8_t buf[32];
  uintptr_t p = (uintptr_t)buf + 13;  // (crossing 16 bytes: within one granule FEAT_LSE2 lets it through)
  if (!sigsetjmp(back, 1)) {
    uint64_t v;
    __asm__ volatile("ldaxr %0, [%1]" : "=r"(v) : "r"(p) : "memory");
    printf("no fault\n");
    return 1;
  }
  printf("sigbus code=%d addr=%d\n", code, addr == p);
  return 0;
}
