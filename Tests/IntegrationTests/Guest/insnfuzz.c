// Random instruction sequences, each run from a fixed register state, the outcome printed as one line:
// the signal (if any) and a hash of the registers, flags, vector registers and scratch memory after it.
// The same seed under Hypervisor.framework and under the translator must print the same lines.
// insnfuzz SEED COUNT [CASE]: with CASE, that case alone, its instructions and state in full; with "list",
// every case's instructions, none run.
// Branches, system instructions and exception generation are replaced by NOPs: a case stays put.
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <ucontext.h>

#define BUF ((uint8_t *)0x100000000ull)  // scratch memory, the registers' targets
#define BUF_SIZE 0x10000
#define CODE ((uint32_t *)0x7000000000ull)
#define N 6

typedef struct {
  uint64_t x[31], sp, nzcv, fpsr;
  uint8_t v[32][16];
} state_t;  // (fuzz_enter, fuzz_exit: x at 0, sp 248, nzcv 256, fpsr 264, v 272)

state_t in, out;
uint64_t host_sp;
static sigjmp_buf env;
static volatile int sig, sigcode;
static volatile uint64_t sigaddr, sigpc;

void fuzz_done(void) { siglongjmp(env, 2); }

// state in x0: everything but x0 and x16 loaded, then the case's own first two instructions load those
__asm__(".text\n.globl fuzz_enter\nfuzz_enter:\n"
        "adrp x1, host_sp\nmov x2, sp\nstr x2, [x1, :lo12:host_sp]\n"
        "ldr x2, [x0, #256]\nmsr nzcv, x2\n"
        "ldr x2, [x0, #264]\nmsr fpsr, x2\n"
        "add x1, x0, #272\n"
        "ldp q0, q1, [x1, #0]\nldp q2, q3, [x1, #32]\nldp q4, q5, [x1, #64]\nldp q6, q7, [x1, #96]\n"
        "ldp q8, q9, [x1, #128]\nldp q10, q11, [x1, #160]\nldp q12, q13, [x1, #192]\nldp q14, q15, [x1, #224]\n"
        "ldp q16, q17, [x1, #256]\nldp q18, q19, [x1, #288]\nldp q20, q21, [x1, #320]\nldp q22, q23, [x1, #352]\n"
        "ldp q24, q25, [x1, #384]\nldp q26, q27, [x1, #416]\nldp q28, q29, [x1, #448]\nldp q30, q31, [x1, #480]\n"
        "ldr x1, [x0, #248]\nmov sp, x1\n"
        "ldp x2, x3, [x0, #16]\nldp x4, x5, [x0, #32]\nldp x6, x7, [x0, #48]\nldp x8, x9, [x0, #64]\n"
        "ldp x10, x11, [x0, #80]\nldp x12, x13, [x0, #96]\nldp x14, x15, [x0, #112]\nldr x17, [x0, #136]\n"
        "ldp x18, x19, [x0, #144]\nldp x20, x21, [x0, #160]\nldp x22, x23, [x0, #176]\nldp x24, x25, [x0, #192]\n"
        "ldp x26, x27, [x0, #208]\nldp x28, x29, [x0, #224]\nldr x30, [x0, #240]\nldr x1, [x0, #8]\n"
        "movz x16, #0x70, lsl #32\nbr x16\n"
        // the case's end: x16 kept in d31, then everything into out
        ".globl fuzz_exit\nfuzz_exit:\n"
        "adrp x16, out\nadd x16, x16, :lo12:out\n"
        "stp x0, x1, [x16, #0]\nstp x2, x3, [x16, #16]\nstp x4, x5, [x16, #32]\nstp x6, x7, [x16, #48]\n"
        "stp x8, x9, [x16, #64]\nstp x10, x11, [x16, #80]\nstp x12, x13, [x16, #96]\nstp x14, x15, [x16, #112]\n"
        "str x17, [x16, #136]\nstp x18, x19, [x16, #144]\nstp x20, x21, [x16, #160]\nstp x22, x23, [x16, #176]\n"
        "stp x24, x25, [x16, #192]\nstp x26, x27, [x16, #208]\nstp x28, x29, [x16, #224]\nstr x30, [x16, #240]\n"
        "fmov x0, d31\nstr x0, [x16, #128]\n"
        "mov x0, sp\nstr x0, [x16, #248]\n"
        "mrs x0, nzcv\nstr x0, [x16, #256]\n"
        "mrs x0, fpsr\nstr x0, [x16, #264]\n"
        "add x1, x16, #272\n"
        "stp q0, q1, [x1, #0]\nstp q2, q3, [x1, #32]\nstp q4, q5, [x1, #64]\nstp q6, q7, [x1, #96]\n"
        "stp q8, q9, [x1, #128]\nstp q10, q11, [x1, #160]\nstp q12, q13, [x1, #192]\nstp q14, q15, [x1, #224]\n"
        "stp q16, q17, [x1, #256]\nstp q18, q19, [x1, #288]\nstp q20, q21, [x1, #320]\nstp q22, q23, [x1, #352]\n"
        "stp q24, q25, [x1, #384]\nstp q26, q27, [x1, #416]\nstp q28, q29, [x1, #448]\nstp q30, q31, [x1, #480]\n"
        "adrp x0, host_sp\nldr x0, [x0, :lo12:host_sp]\nmov sp, x0\n"
        "b fuzz_done\n");
void fuzz_enter(state_t *s);
void fuzz_exit(void);

static uint64_t rng;
static uint64_t next(void) {
  rng ^= rng << 13;
  rng ^= rng >> 7;
  rng ^= rng << 17;
  return rng;
}

static void on_signal(int s, siginfo_t *si, void *uv) {
  ucontext_t *uc = uv;
  sig = s;
  sigcode = si->si_code;
  sigaddr = (uint64_t)si->si_addr;
  sigpc = uc->uc_mcontext.pc;
  for (int k = 0; k < 31; k++) out.x[k] = uc->uc_mcontext.regs[k];
  out.sp = uc->uc_mcontext.sp;
  out.nzcv = uc->uc_mcontext.pstate & 0xF0000000u;
  uint8_t *res = (uint8_t *)uc->uc_mcontext.__reserved;
  for (uint8_t *p = res; p < res + sizeof uc->uc_mcontext.__reserved;) {
    uint32_t magic = ((uint32_t *)p)[0], size = ((uint32_t *)p)[1];
    if (!magic || !size) break;
    if (magic == 0x46508001) {  // fpsimd_context: head, fpsr, fpcr, vregs
      out.fpsr = ((uint32_t *)p)[2];
      memcpy(out.v, p + 16, sizeof out.v);
    }
    p += size;
  }
  siglongjmp(env, 1);
}

// an instruction word that stays within its case
static uint32_t pick(void) {
  for (;;) {
    uint32_t w = (uint32_t)next();
    if (((w >> 26) & 7) == 5) continue;  // branches, exception generation, system
    if (!((w >> 27) & 3)) continue;      // SME, SVE and unallocated: undefined either way, not worth the cases
    if ((w & 0xFFE0FC00) == 0x9AC03000) continue;  // PACGA: the key's own value (the translator offers no PAuth)
    if ((w & 0x3F400000) == 0x08000000 && !((w >> 23) & 1)) {  // a store-exclusive whose status overlaps its data or
      int rs = (w >> 16) & 31, rt2 = (w >> 10) & 31, rn = (w >> 5) & 31, rt = w & 31;  // base: unpredictable
      if (rs == rt || rs == rn || (((w >> 21) & 1) && rs == rt2)) continue;
    }
    return w;
  }
}

static uint64_t fnv(uint64_t h, const void *p, size_t n) {
  for (size_t k = 0; k < n; k++) h = (h ^ ((const uint8_t *)p)[k]) * 0x100000001B3ull;
  return h;
}

int main(int argc, char **argv) {
  if (argc < 3) return 2;
  uint64_t seed = strtoull(argv[1], NULL, 0);
  int count = atoi(argv[2]), list = argc > 3 && !strcmp(argv[3], "list"), only = argc > 3 && !list ? atoi(argv[3]) : -1;
  if (mmap(BUF, BUF_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) != BUF) return 3;
  if (mmap(CODE, 4096, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) != CODE) return 3;
  stack_t ss = {.ss_sp = malloc(65536), .ss_size = 65536};
  sigaltstack(&ss, NULL);
  struct sigaction sa = {0};
  sa.sa_sigaction = on_signal;
  sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
  sigemptyset(&sa.sa_mask);
  int sigs[] = {SIGILL, SIGSEGV, SIGBUS, SIGFPE, SIGTRAP};
  for (int k = 0; k < 5; k++) sigaction(sigs[k], &sa, NULL);
  for (int i = 0; i < count; i++) {
    rng = seed * 0x9E3779B97F4A7C15ull + (uint64_t)i * 0xBF58476D1CE4E5B9ull + 1;
    for (int k = 0; k < 8; k++) next();
    for (size_t k = 0; k < BUF_SIZE / 8; k++) ((uint64_t *)BUF)[k] = next();
    for (int k = 0; k < 31; k++) in.x[k] = next() & 1 ? (uint64_t)BUF + (next() & (BUF_SIZE / 2 - 16)) + BUF_SIZE / 4 : next();
    in.sp = (uint64_t)BUF + BUF_SIZE / 2;
    in.nzcv = next() & 0xF0000000u;
    in.fpsr = 0;
    for (int k = 0; k < 32; k++) for (int b = 0; b < 16; b++) in.v[k][b] = (uint8_t)next();
    uint32_t *c = CODE;
    int n = 0;
    c[n++] = 0xF9404010;  // ldr x16, [x0, #128]
    c[n++] = 0xF9400000;  // ldr x0, [x0]
    int ni = 1 + (int)(next() % N);  // (short ones too: a random word is undefined often enough)
    for (int k = 0; k < ni; k++) c[n++] = pick();
    if (!(n & 1)) c[n++] = 0xD503201F;  // nop: the literal after br lands 8-byte aligned (CODE is page aligned)
    c[n++] = 0x9E67021F;  // fmov d31, x16
    c[n++] = 0x58000050;  // ldr x16, the literal (8 bytes on)
    c[n++] = 0xD61F0200;  // br x16
    *(uint64_t *)&c[n] = (uint64_t)(uintptr_t)fuzz_exit;
    __builtin___clear_cache((char *)CODE, (char *)CODE + 4096);
    if (list) {  // (each case's instructions, nothing run)
      printf("%d", i);
      for (int k = 2; k < ni + 2; k++) printf(" %08x", CODE[k]);
      printf("\n");
      continue;
    }
    if (only >= 0 && i != only) continue;
    sig = sigcode = 0;
    sigaddr = sigpc = 0;
    memset(&out, 0, sizeof out);
    if (!sigsetjmp(env, 1)) fuzz_enter(&in);
    uint64_t h = fnv(0xCBF29CE484222325ull, &out, sizeof out - 16);  // (v31: the epilogue's)
    h = fnv(h, BUF, BUF_SIZE);
    if (sig) printf("%d sig %d code %d pc +%lld addr %#llx %016llx\n", i, sig, sigcode, (long long)(sigpc - (uint64_t)CODE), (unsigned long long)sigaddr, (unsigned long long)h);
    else printf("%d ok %016llx\n", i, (unsigned long long)h);
    if (only >= 0) {
      for (int k = 0; k < ni + 2; k++) printf("  insn %2d %08x\n", k, CODE[k]);
      for (int k = 0; k < 31; k++) printf("  x%-2d %016llx -> %016llx\n", k, (unsigned long long)in.x[k], (unsigned long long)out.x[k]);
      printf("  sp  %016llx -> %016llx\n  nzcv %llx -> %llx fpsr %llx\n", (unsigned long long)in.sp, (unsigned long long)out.sp,
             (unsigned long long)in.nzcv, (unsigned long long)out.nzcv, (unsigned long long)out.fpsr);
      for (int k = 0; k < 31; k++) {
        printf("  v%-2d ", k);
        for (int b = 15; b >= 0; b--) printf("%02x", out.v[k][b]);
        printf("\n");
      }
    }
  }
  return 0;
}
