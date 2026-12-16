// what the host lacks or refuses, as the guest's own signals: a branch to a misaligned address (SIGBUS),
// SB and SSBS where the hardware has them not or the hypervisor traps them (SIGILL), and
// a PSTATE flag write that is there. Under the translator none of them may take the engine down.
#define _GNU_SOURCE
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <ucontext.h>
static sigjmp_buf jb;
static volatile int signo, code;
static volatile unsigned long addr;
static void on(int s, siginfo_t *i, void *uc) { signo = s; code = i->si_code; addr = (unsigned long)i->si_addr; siglongjmp(jb, 1); }
#define TRY(n, ...) do { if (!sigsetjmp(jb, 1)) { __VA_ARGS__; printf("%s ok\n", n); } else printf("%s sig=%d code=%d addr=%s\n", n, signo, code, addr == 1 ? "1" : "pc"); } while (0)
int main(void) {
  struct sigaction sa = {0}; sa.sa_sigaction = on; sa.sa_flags = SA_SIGINFO;
  sigaction(SIGILL, &sa, 0); sigaction(SIGBUS, &sa, 0); sigaction(SIGSEGV, &sa, 0);
  setbuf(stdout, NULL);
  TRY("br1", __asm__ volatile("br %0" ::"r"(1ul) : "memory"));
  TRY("sb", __asm__ volatile(".inst 0xd50331ff" ::: "memory"));
  TRY("ssbs", __asm__ volatile(".inst 0xd503413f" ::: "memory"));
  unsigned long v;  // (SSBS as a register: Hypervisor.framework traps it, the guest's SIGILL all the same)
  TRY("ssbsreg", __asm__ volatile("msr S3_3_C4_C2_6, %1\nmrs %0, S3_3_C4_C2_6\nmsr S3_3_C4_C2_6, xzr" : "=r"(v) : "r"(0x1000ul)));
  TRY("flag", __asm__ volatile(".inst 0xd500411f" ::: "memory", "cc"));
  return 0;
}
