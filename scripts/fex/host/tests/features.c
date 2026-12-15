// Exercise the x86 instructions selected from the vCPU feature registers.
#include <cpuid.h>
#include <stdint.h>
#include <stdio.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "features failed at %d\n", __LINE__); return 1; } } while (0)

int main(void) {
  unsigned a, b, c, d;
  __cpuid_count(1, 0, a, b, c, d);
  // Scalar SSE operations must preserve the high lane, including on AFP.
  double lanes[2] = {1.0, 17.0};
  int value = 21;
  __asm__ volatile("movupd %0, %%xmm0; cvtsi2sd %1, %%xmm0; addsd %%xmm0, %%xmm0; movupd %%xmm0, %0"
                   : "+m"(lanes) : "r"(value) : "xmm0");
  CHECK(lanes[0] == 42.0 && lanes[1] == 17.0);
  if (c & bit_SSE4_2) {
    unsigned crc = ~0u;
    for (const char *p = "123456789"; *p; p++)
      __asm__("crc32b %1, %0" : "+r"(crc) : "m"(*p));
    CHECK(~crc == 0xe3069283u);
  }
  uint64_t out[2];
  if (c & bit_AES) {
    __asm__ volatile("pxor %%xmm0, %%xmm0; aesenc %%xmm0, %%xmm0; movdqu %%xmm0, %0"
                     : "=m"(out) : : "xmm0");
    CHECK(out[0] == 0x6363636363636363ull && out[0] == out[1]);
  }
  if (c & bit_PCLMUL) {
    uint64_t x = 3;
    __asm__ volatile("movq %1, %%xmm0; pclmulqdq $0, %%xmm0, %%xmm0; movdqu %%xmm0, %0"
                     : "=m"(out) : "r"(x) : "xmm0");
    CHECK(out[0] == 5 && out[1] == 0);
  }
  if (d & (1u << 19)) __asm__ volatile("clflush %0" : : "m"(lanes) : "memory");
  // FEX can lower these to Arm reciprocal estimates and mixed-sign dot products.
  float reciprocal;
  __asm__("rcpss %1, %0" : "=x"(reciprocal) : "x"(4.0f));
  CHECK(reciprocal > 0.2499f && reciprocal < 0.2501f);
  __cpuid_count(7, 1, a, b, c, d);
  if (a & (1u << 4)) {  // AVX-VNNI
    const unsigned char u[16] = {255, 128, 1, 2};
    const signed char v[16] = {-1, 2, -3, 5};
    int result[4];
    __asm__ volatile("vmovdqu %1, %%xmm1; vpxor %%xmm0, %%xmm0, %%xmm0; "
                     "%{vex%} vpdpbusd %2, %%xmm1, %%xmm0; vmovdqu %%xmm0, %0"
                     : "=m"(result) : "m"(u), "m"(v) : "xmm0", "xmm1");
    CHECK(result[0] == 8 && !result[1] && !result[2] && !result[3]);
  }
  puts("ok");
}
