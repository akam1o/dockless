// accesses across a page boundary at every offset: loads, stores, pairs, vectors; across boundaries where the
// page number carries into its high bits, the second page touched first (a software TLB must not take the
// two pages for one); then a load and a store into an unmapped page fault, at an address in the access
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <setjmp.h>
#include <arm_neon.h>
static sigjmp_buf jb;
static volatile uintptr_t fault_at;
static void on_segv(int sig, siginfo_t *si, void *uc) { fault_at = (uintptr_t)si->si_addr; siglongjmp(jb, 1); }
int main(void) {
  uint8_t *p = mmap(NULL, 3 * 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  uint8_t *b = p + 4096;  // the boundary
  int bad = 0;
  for (int k = 0; k < 3 * 4096; k++) p[k] = (uint8_t)(k * 7 + 3);
  for (int off = 1; off < 16; off++) {
    uint8_t *a = b - off;
    uint64_t x; uint32_t w; uint16_t h; memcpy(&x, a, 8); memcpy(&w, a, 4); memcpy(&h, a, 2);
    uint64_t gx = *(volatile uint64_t *)a; uint32_t gw = *(volatile uint32_t *)a; uint16_t gh = *(volatile uint16_t *)a;
    if (off < 8 && gx != x) bad++, printf("ldr x off %d\n", off);
    if (off < 4 && gw != w) bad++, printf("ldr w off %d\n", off);
    if (off < 2 && gh != h) bad++, printf("ldrh off %d\n", off);
    uint64_t l0, l1;
    __asm__ volatile("ldp %0, %1, [%2]" : "=r"(l0), "=r"(l1) : "r"(a) : "memory");
    uint64_t e0, e1; memcpy(&e0, a, 8); memcpy(&e1, a + 8, 8);
    if (l0 != e0 || l1 != e1) bad++, printf("ldp off %d\n", off);
    uint8x16_t v = vld1q_u8(a); uint8_t out[16]; vst1q_u8(out, v);
    if (memcmp(out, a, 16)) bad++, printf("ld1 off %d\n", off);
    // stores
    uint8_t save[32]; memcpy(save, a - 8, 32);
    uint64_t s0 = 0x1122334455667788ull ^ off, s1 = 0x99AABBCCDDEEFF00ull ^ off;
    __asm__ volatile("stp %0, %1, [%2]" :: "r"(s0), "r"(s1), "r"(a) : "memory");
    uint64_t c0, c1; memcpy(&c0, a, 8); memcpy(&c1, a + 8, 8);
    if (c0 != s0 || c1 != s1) bad++, printf("stp off %d\n", off);
    if (memcmp(a - 8, save, 8) || memcmp(a + 16, save + 24, 8)) bad++, printf("stp spill off %d\n", off);
    *(volatile uint32_t *)a = 0xDEADBEEF ^ off; memcpy(&w, a, 4);
    if (off < 4 && w != (0xDEADBEEFu ^ off)) bad++, printf("str w off %d\n", off);
    memcpy(a - 8, save, 32);
  }
  static const uint64_t edges[] = {1ull << 36, 0x3000000000ull, 1ull << 40};
  for (int k = 0; k < 3; k++) {
    volatile uint32_t *edge = (uint32_t *)(uintptr_t)edges[k];
    if (mmap((char *)edge - 4096, 8192, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == MAP_FAILED) {
      printf("mmap %#llx\n", (unsigned long long)edges[k]);
      bad++;
      continue;
    }
    edge[-1] = 0x99887766;
    edge[0] = 0x33445566;
    uint32_t high = edge[0];  // (the second page's entry, filled first)
    uint64_t word;
    __asm__ volatile("ldr %0, [%1]" : "=r"(word) : "r"(edge - 1) : "memory");
    if (high != 0x33445566 || word != 0x3344556699887766ull) bad++, printf("carry %#llx: %016llx\n", (unsigned long long)edges[k], (unsigned long long)word);
    __asm__ volatile("str %0, [%1]" :: "r"(0x0102030405060708ull), "r"(edge - 1) : "memory");
    if (edge[-1] != 0x05060708 || edge[0] != 0x01020304) bad++, printf("carry store %#llx\n", (unsigned long long)edges[k]);
    munmap((char *)edge - 4096, 8192);
  }
  struct sigaction sa = {0}; sa.sa_sigaction = on_segv; sa.sa_flags = SA_SIGINFO; sigaction(SIGSEGV, &sa, NULL);
  munmap(p + 8192, 4096);
  uint8_t *c = p + 8192 - 4;
  if (!sigsetjmp(jb, 1)) { (void)*(volatile uint64_t *)c; printf("no fault\n"); bad++; }
  else if (fault_at < (uintptr_t)c || fault_at > (uintptr_t)p + 8192) { printf("fault at %#lx\n", (unsigned long)fault_at); bad++; }
  if (!sigsetjmp(jb, 1)) { *(volatile uint64_t *)c = 1; printf("no store fault\n"); bad++; }
  printf(bad ? "cross FAIL\n" : "cross ok\n");
  return bad != 0;
}
