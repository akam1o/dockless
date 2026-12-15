// Flags and polling must survive fast hits on indirect exits.
#define _GNU_SOURCE
#include <signal.h>
#include <stdio.h>
#include <unistd.h>

static volatile sig_atomic_t done;
static void stop(int sig) { done = sig; }

int main(void) {
  // Pass flags through a register call, tail jump and return. Change
  // targets at the same site and check both outcomes after the return.
  for (unsigned i = 0; i < 1024; ++i) {
    unsigned v;
    __asm__ volatile(
        "lea 1f(%%rip),%%rax\n"
        "lea 2f(%%rip),%%rcx\n"
        "lea 3f(%%rip),%%rdx\n"
        "test $1,%1\n"
        "cmovnz %%rdx,%%rcx\n"
        "cmp $512,%1\n"
        "call *%%rax\n"
        "adc $0,%%eax\n"
        "jmp 4f\n"
        "1: jmp *%%rcx\n"
        "2: mov $10,%%eax\n"
        "ret\n"
        "3: mov $20,%%eax\n"
        "ret\n"
        "4:"
        : "=&a"(v) : "r"(i) : "rcx", "rdx", "cc", "memory");
    if (v != (i & 1 ? 20u : 10u) + (i < 512)) return 1;
  }

  // Only the indirect jump goes backwards. The handler must be able
  // to break the loop even when the destination stays in the L1.
  signal(SIGALRM, stop);
  ualarm(20000, 0);
  __asm__ volatile("lea 1f(%%rip),%%rax\n"
                   "1: cmpl $0,%0\n"
                   "jne 2f\n"
                   "jmp *%%rax\n"
                   "2:"
                   : : "m"(done) : "rax", "cc", "memory");
  if (done != SIGALRM) return 2;
  puts("ok");
}
