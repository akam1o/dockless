// The vDSO the engine maps into an arm64, x86-64 or i386 process (vm/vdso.c): the time calls answered from the counter and
// the engine's data page, [vvar], 16 KB below this object; anything else goes to the system call. build.sh compiles
// it into Sources/CDockless/vm/vdso_image.h.
#include "../../Sources/CDockless/vm/vdso_data.h"

extern const struct dkl_vvar _dkl_vvar __attribute__((visibility("hidden")));  // (vdso.lds)

struct timespec64 { int64_t tv_sec, tv_nsec; };
struct timespec_l { long tv_sec, tv_nsec; };  // the native timespec: 32-bit on i386
struct timeval_l { long tv_sec, tv_usec; };

#if defined(__aarch64__)
#define NR_GETTIME 113
#define NR_GETRES 114
#define NR_GETTIMEOFDAY 169
static inline long sys2(long nr, long a, long b) {
  register long x8 __asm__("x8") = nr, x0 __asm__("x0") = a, x1 __asm__("x1") = b;
  __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1) : "memory");
  return x0;
}
// counter - last: the virtual counter, read after what came before it (isb), as Linux's vDSO reads it
static inline uint64_t ticks_since(uint64_t last) {
  uint64_t v;
  __asm__ volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(v)::"memory");
  return v - last;
}
#elif defined(__x86_64__)
#define NR_GETTIME 228
#define NR_GETRES 229
#define NR_GETTIMEOFDAY 96
#define NR_TIME 201
static inline long sys2(long nr, long a, long b) {
  long r;
  __asm__ volatile("syscall" : "=a"(r) : "a"(nr), "D"(a), "S"(b) : "rcx", "r11", "memory");
  return r;
}
// FEX's RDTSC is the counter shifted left by tsc_shift, its top bits gone: the difference, shifted back. RDTSCP, as
// FEX reads it after the loads before it (CNTVCTSS_EL0, or isb first): its RDTSC, even after an lfence, may be read
// ahead of them, behind a reading another thread published
static inline uint64_t ticks_since(uint64_t last) {
  uint32_t lo, hi, aux;
  __asm__ volatile("rdtscp" : "=a"(lo), "=d"(hi), "=c"(aux)::"memory");
  uint32_t s = _dkl_vvar.tsc_shift;
  return ((((uint64_t)hi << 32) | lo) - (last << s)) >> s;
}
#elif defined(__i386__)
#define NR_GETTIME 265
#define NR_GETRES 266
#define NR_GETTIMEOFDAY 78
#define NR_GETTIME64 403
#define NR_GETRES64 406
static inline long sys2(long nr, long a, long b) {
  long r;
  __asm__ volatile("int $0x80" : "=a"(r) : "a"(nr), "b"(a), "c"(b) : "memory");
  return r;
}
static inline uint64_t ticks_since(uint64_t last) {  // (as x86-64's)
  uint32_t lo, hi, aux;
  __asm__ volatile("rdtscp" : "=a"(lo), "=d"(hi), "=c"(aux)::"memory");
  uint32_t s = _dkl_vvar.tsc_shift;
  return ((((uint64_t)hi << 32) | lo) - (last << s)) >> s;
}
#else
#error "no vDSO for this architecture"
#endif

// The clock k now, in ns: the page read between two equal even sequence numbers
static inline uint64_t now_ns(int k) {
  const volatile struct dkl_vvar *v = &_dkl_vvar;
  for (;;) {
    uint32_t s = __atomic_load_n(&v->seq, __ATOMIC_ACQUIRE);
    if (s & 1) continue;
    struct dkl_vclock c = {v->clock[k].base_ns, v->clock[k].mult};
    uint64_t d = ticks_since(v->cycle_last);
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    if (__atomic_load_n(&v->seq, __ATOMIC_RELAXED) == s) return dkl_vclock_ns(&c, d);
  }
}

// ns as seconds and the nanoseconds past them (no 64-bit division: i386's has no libgcc here)
static inline uint64_t split_ns(uint64_t ns, uint32_t *rest) {
  uint64_t s = dkl_ns_to_s(ns);
  *rest = (uint32_t)(ns - s * 1000000000);
  return s;
}

// A clock id is an int (clockid_t): what a register holds above it is not the caller's (AAPCS64 and the x86-64
// psABI leave it unspecified), so it is not looked at, as Linux's vDSO does not look at it.
static int do_gettime(int id, struct timespec_l *ts) {
  int k = dkl_vclock_of(id);
  if (k < 0) return (int)sys2(NR_GETTIME, id, (long)ts);
  uint32_t n;
  ts->tv_sec = (long)split_ns(now_ns(k), &n);
  ts->tv_nsec = (long)n;
  return 0;
}

static int do_gettimeofday(struct timeval_l *tv, void *tz) {
  if (tv) {
    uint32_t n;
    tv->tv_sec = (long)split_ns(now_ns(DKL_VREAL), &n);
    tv->tv_usec = (long)(n / 1000);
  }
  if (tz) {  // (the system call's: zero minutes west, no DST)
    ((int32_t *)tz)[0] = 0;
    ((int32_t *)tz)[1] = 0;
  }
  return 0;
}

static int do_getres(int id, struct timespec_l *res) {
  if (dkl_vclock_of(id) < 0) return (int)sys2(NR_GETRES, id, (long)res);
  if (res) {
    res->tv_sec = 0;
    res->tv_nsec = DKL_VRES_NS;
  }
  return 0;
}

#if defined(__aarch64__)
int __kernel_clock_gettime(int id, struct timespec_l *ts) { return do_gettime(id, ts); }
int __kernel_gettimeofday(struct timeval_l *tv, void *tz) { return do_gettimeofday(tv, tz); }
int __kernel_clock_getres(int id, struct timespec_l *res) { return do_getres(id, res); }
// where a handler without SA_RESTORER returns: no unwind information, so unwinders recognize the two instructions
// (libgcc's and gdb's signal frame fallback, as with the page this replaced)
__asm__(".text\n\t.globl __kernel_rt_sigreturn\n\t.type __kernel_rt_sigreturn, %function\n"
        "__kernel_rt_sigreturn:\n\tmov x8, #139\n\tsvc #0\n\t.size __kernel_rt_sigreturn, .-__kernel_rt_sigreturn\n");
#else
int __vdso_clock_gettime(int id, struct timespec_l *ts) { return do_gettime(id, ts); }
int __vdso_gettimeofday(struct timeval_l *tv, void *tz) { return do_gettimeofday(tv, tz); }
int __vdso_clock_getres(int id, struct timespec_l *res) { return do_getres(id, res); }
long __vdso_time(long *t) {  // (i386's time_t: 32 bits, as Linux's vdso32)
  long s = (long)dkl_ns_to_s(now_ns(DKL_VREAL));
  if (t) *t = s;
  return s;
}
#endif

#if defined(__i386__)
// the 64-bit time_t calls of i386's vDSO
int __vdso_clock_gettime64(int id, struct timespec64 *ts) {
  int k = dkl_vclock_of(id);
  if (k < 0) return (int)sys2(NR_GETTIME64, id, (long)ts);
  uint32_t n;
  ts->tv_sec = (int64_t)split_ns(now_ns(k), &n);
  ts->tv_nsec = n;
  return 0;
}
int __vdso_clock_getres_time64(int id, struct timespec64 *res) {
  if (dkl_vclock_of(id) < 0) return (int)sys2(NR_GETRES64, id, (long)res);
  if (res) {
    res->tv_sec = 0;
    res->tv_nsec = DKL_VRES_NS;
  }
  return 0;
}
// the system call entry glibc takes (AT_SYSINFO), and where handlers without SA_RESTORER return: Linux's
// instructions, which unwinders recognize (no unwind information)
__asm__(".text\n\t.globl __kernel_vsyscall\n\t.type __kernel_vsyscall, @function\n"
        "__kernel_vsyscall:\n\tint $0x80\n\tret\n\t.size __kernel_vsyscall, .-__kernel_vsyscall\n"
        "\t.globl __kernel_sigreturn\n\t.type __kernel_sigreturn, @function\n"
        "__kernel_sigreturn:\n\tpopl %eax\n\tmovl $119, %eax\n\tint $0x80\n\t.size __kernel_sigreturn, .-__kernel_sigreturn\n"
        "\t.globl __kernel_rt_sigreturn\n\t.type __kernel_rt_sigreturn, @function\n"
        "__kernel_rt_sigreturn:\n\tmovl $173, %eax\n\tint $0x80\n\t.size __kernel_rt_sigreturn, .-__kernel_rt_sigreturn\n");
#endif
