// page-crossing post-index stores racing an mprotect of the second page: a fault points at the store, its
// base as it was (no writeback), and the store runs again once the handler has made the page writable
#define _GNU_SOURCE
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdint.h>
#include <sys/mman.h>
#include <ucontext.h>
#include <unistd.h>
static char *mem; static volatile long faults, badpc, done;
static void on(int s, siginfo_t *i, void *u) {
  ucontext_t *uc = u;
  faults++;
  if (*(uint32_t *)uc->uc_mcontext.pc != 0xF8008422u || uc->uc_mcontext.regs[1] != (uintptr_t)(mem + 4092)) badpc++;
  mprotect(mem + 4096, 4096, PROT_READ | PROT_WRITE);
}
static void *flip(void *a) {
  while (!done) { mprotect(mem + 4096, 4096, PROT_READ); mprotect(mem + 4096, 4096, PROT_READ | PROT_WRITE); }
  return 0;
}
int main(void) {
  mem = mmap(0, 8192, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  struct sigaction sa = {0}; sa.sa_sigaction = on; sa.sa_flags = SA_SIGINFO; sigaction(SIGSEGV, &sa, 0);
  pthread_t t; pthread_create(&t, 0, flip, 0);
  for (long k = 0; k < 1000000; k++) {
    register uintptr_t x1 __asm__("x1") = (uintptr_t)(mem + 4092);
    register uint64_t x2 __asm__("x2") = k;
    __asm__ volatile("1: str x2, [x1], #8" : "+r"(x1) : "r"(x2) : "memory");
    if (x1 != (uintptr_t)(mem + 4100)) { printf("base %#lx at %ld\n", (unsigned long)x1, k); return 1; }
  }
  done = 1; pthread_join(t, 0);
  printf(badpc ? "store race: %ld of %ld faults elsewhere\n" : "store race ok\n", badpc, faults);
  return badpc != 0;
}
