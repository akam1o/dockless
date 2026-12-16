// The time data page ([vvar]) the engine writes (vm/vdso.c) and the guest's vDSO reads (contrib/vdso). Both sides
// compile this header: keep it to plain C, no host or Linux headers.
#pragma once
#include <stdint.h>

enum { DKL_VREAL, DKL_VMONO, DKL_VCLOCKS };

// ns = base_ns + (((counter - cycle_last) * mult) >> 32): a clock as a line through the anchor
struct dkl_vclock {
  uint64_t base_ns;  // the clock at cycle_last
  uint64_t mult;     // ns per counter tick, 32.32 fixed point
};

struct dkl_vvar {
  uint32_t seq;         // odd while the engine rewrites the rest
  uint32_t tsc_shift;   // an x86 task's RDTSC is the counter shifted left by this (FEX's TSCScale)
  uint64_t cycle_last;  // the guest's virtual counter (CNTVCT_EL0) at the anchor
  struct dkl_vclock clock[DKL_VCLOCKS];
};

#define DKL_VRES_NS 1000  // what clock_getres says for the clocks below (the system call's answer)

// The Linux clock ids the page answers, as the engine's clock_gettime maps them onto the Mac's clocks:
// REALTIME and REALTIME_COARSE; MONOTONIC, MONOTONIC_RAW, MONOTONIC_COARSE and BOOTTIME. Others: -1.
static inline int dkl_vclock_of(int64_t id) {
  return id == 0 || id == 5 ? DKL_VREAL : id == 1 || id == 4 || id == 6 || id == 7 ? DKL_VMONO : -1;
}

_Static_assert(sizeof(struct dkl_vvar) == 48, "the same layout for i386's vDSO (8-byte fields at 8-byte offsets)");

// Products without a 128-bit type for i386's vDSO (and no libgcc call: 32x32 multiplies only)
static inline uint64_t dkl_mul32(uint32_t a, uint32_t b) { return (uint64_t)a * b; }
// (a * b) >> 32, its low 64 bits
static inline uint64_t dkl_mul_shr32(uint64_t a, uint64_t b) {
#ifdef __SIZEOF_INT128__
  return (uint64_t)(((unsigned __int128)a * b) >> 32);
#else
  uint32_t al = (uint32_t)a, ah = (uint32_t)(a >> 32), bl = (uint32_t)b, bh = (uint32_t)(b >> 32);
  return (dkl_mul32(al, bl) >> 32) + dkl_mul32(al, bh) + dkl_mul32(ah, bl) + ((uint64_t)(ah * bh) << 32);
#endif
}
// (a * b) >> 64
static inline uint64_t dkl_mulhi(uint64_t a, uint64_t b) {
#ifdef __SIZEOF_INT128__
  return (uint64_t)(((unsigned __int128)a * b) >> 64);
#else
  uint32_t al = (uint32_t)a, ah = (uint32_t)(a >> 32), bl = (uint32_t)b, bh = (uint32_t)(b >> 32);
  uint64_t ll = dkl_mul32(al, bl), lh = dkl_mul32(al, bh), hl = dkl_mul32(ah, bl), hh = dkl_mul32(ah, bh);
  uint64_t mid = (ll >> 32) + (uint32_t)lh + (uint32_t)hl;
  return hh + (lh >> 32) + (hl >> 32) + (mid >> 32);
#endif
}
// ns / 1000000000, without a 64-bit division (the compilers' own reciprocal)
static inline uint64_t dkl_ns_to_s(uint64_t ns) { return dkl_mulhi(ns >> 9, 0x44B82FA09B5A53ull) >> 11; }

// delta: counter - cycle_last, already reduced to the counter's width; a reading from before the anchor
// (another CPU's counter a little behind) counts as the anchor itself
static inline uint64_t dkl_vclock_ns(const struct dkl_vclock *c, uint64_t delta) {
  if ((int64_t)delta < 0) delta = 0;
  return c->base_ns + dkl_mul_shr32(delta, c->mult);
}
