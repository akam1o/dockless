// Delivery on an alternate stack, siginfo, saved mask, and rt_sigreturn.
#define _GNU_SOURCE
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <ucontext.h>
#include <unistd.h>

static unsigned char stack[65536];
static volatile sig_atomic_t caught;
static void handler(int sig, siginfo_t *si, void *uc) {
  volatile int here;
  uintptr_t p = (uintptr_t)&here;
  if (p < (uintptr_t)stack || p >= (uintptr_t)stack + sizeof stack) _exit(2);
  if (sig != SIGUSR1 || si->si_signo != sig || !((ucontext_t *)uc)->uc_mcontext.gregs[REG_RIP]) _exit(3);
  caught++;
}
int main(void) {
  stack_t ss = {.ss_sp = stack, .ss_size = sizeof stack};
  struct sigaction sa = {.sa_flags = SA_SIGINFO | SA_ONSTACK, .sa_sigaction = handler};
  if (sigaltstack(&ss, NULL) || sigaction(SIGUSR1, &sa, NULL)) return 1;
  if (raise(SIGUSR1) || raise(SIGUSR1) || caught != 2) return 4;
  puts("signal=2 altstack=1");
}
