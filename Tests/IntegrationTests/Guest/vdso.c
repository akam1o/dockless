// The vDSO: found through AT_SYSINFO_EHDR, its symbols by name and version, [vdso] and [vvar] in maps; its clocks
// never behind the system call's or each other's (across threads too), the system call's never behind them; the
// calls it cannot answer passed on; a handler without SA_RESTORER returning through __kernel_rt_sigreturn; the data
// page not writable; a fork's child still reading it. Prints realtime NS last, for the host to compare. Built for
// arm64 (__kernel_*, LINUX_2.6.39), x86-64 (__vdso_*, LINUX_2.6, no sigreturn: x86-64 handlers have SA_RESTORER) and
// i386 (its 64-bit time calls checked like the others, the 32-bit ones against them; __kernel_vsyscall at AT_SYSINFO;
// __kernel_sigreturn and __kernel_rt_sigreturn, LINUX_2.5).
#define _GNU_SOURCE
#include <elf.h>
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define FAIL(...) do { printf(__VA_ARGS__); printf("\n"); exit(1); } while (0)

// the calls' own structures, whatever libc's time_t: 64-bit seconds for clock_gettime (i386's *64 calls), the
// native long for gettimeofday and i386's 32-bit clock_gettime
struct ts64 { int64_t tv_sec, tv_nsec; };
struct tsl { long tv_sec, tv_nsec; };
struct tvl { long tv_sec, tv_usec; };
typedef int (*gettime_t)(clockid_t, struct ts64 *);
typedef int (*gettimeofday_t)(struct tvl *, void *);
static gettime_t vgettime, vgetres;
static gettimeofday_t vgettimeofday;
static uintptr_t vsigreturn;

// a symbol of the vDSO by name and version, through its dynamic section (DT_HASH, DT_VERSYM, DT_VERDEF)
#if UINTPTR_MAX == 0xffffffff
#define E(t) Elf32_##t
#else
#define E(t) Elf64_##t
#endif
static uintptr_t vsym(uintptr_t base, const char *name, const char *version) {
  E(Ehdr) *eh = (E(Ehdr) *)base;
  E(Phdr) *ph = (E(Phdr) *)(base + eh->e_phoff);
  intptr_t bias = 0;
  E(Dyn) *dyn = NULL;
  for (int i = 0; i < eh->e_phnum; i++) {
    if (ph[i].p_type == PT_LOAD) bias = (intptr_t)base + (intptr_t)ph[i].p_offset - (intptr_t)ph[i].p_vaddr;
    if (ph[i].p_type == PT_DYNAMIC) dyn = (E(Dyn) *)(base + ph[i].p_offset);
  }
  if (!dyn) FAIL("no PT_DYNAMIC");
  E(Sym) *syms = NULL;
  const char *strs = NULL;
  uint32_t *hash = NULL;
  uint16_t *versym = NULL;
  E(Verdef) *verdef = NULL;
  for (; dyn->d_tag; dyn++) {
    uintptr_t p = (uintptr_t)(dyn->d_un.d_ptr + bias);
    if (dyn->d_tag == DT_SYMTAB) syms = (E(Sym) *)p;
    if (dyn->d_tag == DT_STRTAB) strs = (const char *)p;
    if (dyn->d_tag == DT_HASH) hash = (uint32_t *)p;
    if (dyn->d_tag == DT_VERSYM) versym = (uint16_t *)p;
    if (dyn->d_tag == DT_VERDEF) verdef = (E(Verdef) *)p;
  }
  if (!syms || !strs || !hash || !versym || !verdef) FAIL("dynamic section incomplete");
  for (uint32_t i = 1; i < hash[1]; i++) {
    if (strcmp(strs + syms[i].st_name, name) || !syms[i].st_value) continue;
    for (E(Verdef) *d = verdef;; d = (E(Verdef) *)((char *)d + d->vd_next)) {
      E(Verdaux) *aux = (E(Verdaux) *)((char *)d + d->vd_aux);
      if (d->vd_ndx == (versym[i] & 0x7fff) && !strcmp(strs + aux->vda_name, version)) return syms[i].st_value + bias;
      if (!d->vd_next) break;
    }
  }
  return 0;
}

#if defined(__i386__)
#define NR_GETTIME 403  // clock_gettime64, clock_getres_time64
#define NR_GETRES 406
#else
#define NR_GETTIME SYS_clock_gettime
#define NR_GETRES SYS_clock_getres
#endif
#define NS(t) ((uint64_t)(t).tv_sec * 1000000000 + (uint64_t)(t).tv_nsec)
static uint64_t vnow(clockid_t id) {
  struct ts64 t;
  if (vgettime(id, &t)) FAIL("vdso clock_gettime(%d) failed", (int)id);
  return NS(t);
}
static uint64_t snow(clockid_t id) {
  struct ts64 t;
  if (syscall(NR_GETTIME, id, &t)) FAIL("clock_gettime(%d) failed", (int)id);
  return NS(t);
}

// read in turn through the vDSO, libc and the system call: never one behind the one before
static void ordered(clockid_t id, int rounds) {
  uint64_t last = 0;
  for (int i = 0; i < rounds; i++) {
    struct timespec t;
    uint64_t a = vnow(id);
    clock_gettime(id, &t);
    uint64_t b = NS(t), c = i % 256 ? b : snow(id);
    if (a < last || b < a || c < b) FAIL("clock %d went back: %llu %llu %llu after %llu", (int)id, (unsigned long long)a,
                                         (unsigned long long)b, (unsigned long long)c, (unsigned long long)last);
    last = c;
  }
}

// threads on several vCPUs: a reading made after another thread's was published is never behind it
static _Atomic uint64_t seen;
static void *racer(void *arg) {
  (void)arg;
  for (int i = 0; i < 100000; i++) {
    uint64_t before = atomic_load(&seen), v = vnow(CLOCK_MONOTONIC);
    if (v < before) FAIL("monotonic behind another thread's: %llu < %llu", (unsigned long long)v, (unsigned long long)before);
    uint64_t cur = before;
    while (cur < v && !atomic_compare_exchange_weak(&seen, &cur, v)) {}
  }
  return NULL;
}

static volatile sig_atomic_t handled;
static volatile uintptr_t handler_lr;
static void on_usr1(int sig) {
  (void)sig;
  handled++;
  handler_lr = (uintptr_t)__builtin_return_address(0);
}
static void on_usr1_info(int sig, siginfo_t *si, void *uc) {
  (void)si, (void)uc;
  on_usr1(sig);
  handler_lr = (uintptr_t)__builtin_return_address(0);
}
// a handler without SA_RESTORER (the raw call: libc adds one): where it returns
static uintptr_t returns_to(void *handler, unsigned long flags) {
  struct { void *handler; unsigned long flags; void *restorer; uint32_t mask[2]; } sa = {handler, flags, 0, {0, 0}};
  if (syscall(SYS_rt_sigaction, SIGUSR1, &sa, NULL, 8)) FAIL("rt_sigaction");
  int before = handled;
  kill(getpid(), SIGUSR1);
  if (handled != before + 1) FAIL("handler without SA_RESTORER did not run");
  return handler_lr;
}

#if defined(__aarch64__)
#define SYM(name) "__kernel_" name
#define VERSION "LINUX_2.6.39"
#elif defined(__i386__)
#define SYM(name) "__vdso_" name "64"  // (clock_gettime64, clock_getres_time64: fixed below)
#define VERSION "LINUX_2.6"
#else
#define SYM(name) "__vdso_" name
#define VERSION "LINUX_2.6"
#endif

int main(void) {
  setbuf(stdout, NULL);
  uintptr_t base = getauxval(AT_SYSINFO_EHDR);
  if (!base) FAIL("no AT_SYSINFO_EHDR");
  if (memcmp((void *)base, ELFMAG, SELFMAG)) FAIL("AT_SYSINFO_EHDR is no ELF header");
  printf("ehdr ok\n");

  vgettime = (gettime_t)vsym(base, SYM("clock_gettime"), VERSION);
#if defined(__i386__)
  vgetres = (gettime_t)vsym(base, "__vdso_clock_getres_time64", VERSION);
  vgettimeofday = (gettimeofday_t)vsym(base, "__vdso_gettimeofday", VERSION);
#else
  vgetres = (gettime_t)vsym(base, SYM("clock_getres"), VERSION);
  vgettimeofday = (gettimeofday_t)vsym(base, SYM("gettimeofday"), VERSION);
#endif
#if defined(__aarch64__)
  vsigreturn = vsym(base, "__kernel_rt_sigreturn", VERSION);
  if (vsym(base, "__kernel_clock_gettime", "LINUX_2.6")) FAIL("a symbol under another version");
#else
  long (*vtime)(long *) = (long (*)(long *))vsym(base, "__vdso_time", VERSION);
  long secs = vtime ? vtime(NULL) : 0;
  if (!vtime || secs < 1700000000 || secs > (long)time(NULL)) FAIL("__vdso_time: %ld", secs);
  vsigreturn = 1;
#endif
#if defined(__i386__)
  // the 32-bit calls, against the 64-bit one
  int (*gettime32)(clockid_t, struct tsl *) = (int (*)(clockid_t, struct tsl *))vsym(base, "__vdso_clock_gettime", VERSION);
  int (*getres32)(clockid_t, struct tsl *) = (int (*)(clockid_t, struct tsl *))vsym(base, "__vdso_clock_getres", VERSION);
  struct tsl t32, r32;
  uint64_t lo = vnow(CLOCK_MONOTONIC);
  if (!gettime32 || !getres32 || gettime32(CLOCK_MONOTONIC, &t32) || NS(t32) < lo || NS(t32) > vnow(CLOCK_MONOTONIC) ||
      getres32(CLOCK_MONOTONIC, &r32) || r32.tv_sec != 0 || r32.tv_nsec != 1000)
    FAIL("32-bit time calls");
  // the system call entry: AT_SYSINFO, and a call through it
  uintptr_t vsys = vsym(base, "__kernel_vsyscall", "LINUX_2.5");
  long self;
  if (!vsys || getauxval(AT_SYSINFO) != vsys) FAIL("AT_SYSINFO %lx, __kernel_vsyscall %lx", (unsigned long)getauxval(AT_SYSINFO), (unsigned long)vsys);
  __asm__ volatile("call *%1" : "=a"(self) : "r"(vsys), "a"(SYS_getpid) : "memory");
  if (self != getpid()) FAIL("getpid through __kernel_vsyscall: %ld", self);
#endif
  if (!vgettime || !vgetres || !vgettimeofday || !vsigreturn) FAIL("symbols missing");
  printf("symbols ok\n");

  FILE *f = fopen("/proc/self/maps", "r");
  char line[512];
  uintptr_t vvar_lo = 0, vvar_hi = 0, vdso_lo = 0;
  char vvar_perm[5] = "", vdso_perm[5] = "";
  while (f && fgets(line, sizeof line, f)) {
    unsigned long lo, hi;
    char perm[5];
    if (sscanf(line, "%lx-%lx %4s", &lo, &hi, perm) != 3) continue;
    if (strstr(line, "[vvar]")) { vvar_lo = lo; vvar_hi = hi; memcpy(vvar_perm, perm, 5); }
    if (strstr(line, "[vdso]")) { vdso_lo = lo; memcpy(vdso_perm, perm, 5); }
  }
  if (f) fclose(f);
  if (vdso_lo != base || strcmp(vdso_perm, "r-xp")) FAIL("[vdso] %lx %s, the header at %lx", (unsigned long)vdso_lo, vdso_perm, (unsigned long)base);
  if (!vvar_lo || vvar_hi > base || strncmp(vvar_perm, "r--", 3)) FAIL("[vvar] %lx-%lx %s", (unsigned long)vvar_lo, (unsigned long)vvar_hi, vvar_perm);
  printf("maps ok\n");

  ordered(CLOCK_MONOTONIC, 100000);
  ordered(CLOCK_REALTIME, 100000);
  ordered(CLOCK_BOOTTIME, 10000);
  ordered(CLOCK_MONOTONIC_RAW, 10000);
  uint64_t c0 = vnow(CLOCK_MONOTONIC_COARSE), c1 = snow(CLOCK_MONOTONIC_COARSE), r0 = vnow(CLOCK_REALTIME_COARSE);
  if (c1 < c0 || r0 < 1700000000ull * 1000000000) FAIL("coarse clocks: %llu %llu %llu", (unsigned long long)c0, (unsigned long long)c1, (unsigned long long)r0);
  struct tvl tv;
  uint64_t before = vnow(CLOCK_REALTIME);
  if (vgettimeofday(&tv, NULL)) FAIL("vdso gettimeofday failed");
  uint64_t tod = (uint64_t)tv.tv_sec * 1000000000 + (uint64_t)tv.tv_usec * 1000, after = vnow(CLOCK_REALTIME);
  if (tod + 1000 < before || tod > after) FAIL("gettimeofday %llu outside %llu..%llu", (unsigned long long)tod, (unsigned long long)before, (unsigned long long)after);
  printf("clocks ok\n");

  pthread_t th[4];
  for (int i = 0; i < 4; i++) pthread_create(&th[i], NULL, racer, NULL);
  for (int i = 0; i < 4; i++) pthread_join(th[i], NULL);
  printf("threads ok\n");

  clockid_t ids[] = {CLOCK_REALTIME, CLOCK_MONOTONIC, CLOCK_PROCESS_CPUTIME_ID, CLOCK_THREAD_CPUTIME_ID, CLOCK_MONOTONIC_RAW,
                     CLOCK_REALTIME_COARSE, CLOCK_MONOTONIC_COARSE, CLOCK_BOOTTIME};
  for (unsigned i = 0; i < sizeof ids / sizeof *ids; i++) {
    struct ts64 a, b;
    if (vgetres(ids[i], &a) || syscall(NR_GETRES, ids[i], &b) || a.tv_sec != b.tv_sec || a.tv_nsec != b.tv_nsec)
      FAIL("clock_getres(%d): %lld.%09lld, the system call's %lld.%09lld", (int)ids[i], (long long)a.tv_sec, (long long)a.tv_nsec,
           (long long)b.tv_sec, (long long)b.tv_nsec);
  }
  struct ts64 cpu;  // (a clock the page has not: the system call's answer)
  if (vgettime(CLOCK_PROCESS_CPUTIME_ID, &cpu) || NS(cpu) == 0 || NS(cpu) > snow(CLOCK_PROCESS_CPUTIME_ID)) FAIL("CPU time through the vdso");
  printf("fallback ok\n");

#if defined(__aarch64__)
  uintptr_t to = returns_to((void *)on_usr1, 0);
  if (to != vsigreturn) FAIL("handler without SA_RESTORER returning to %lx, not %lx", (unsigned long)to, (unsigned long)vsigreturn);
#elif defined(__i386__)
  uintptr_t plain = vsym(base, "__kernel_sigreturn", "LINUX_2.5"), rt = vsym(base, "__kernel_rt_sigreturn", "LINUX_2.5");
  uintptr_t to = returns_to((void *)on_usr1, 0), to_rt = returns_to((void *)on_usr1_info, SA_SIGINFO);
  if (!plain || !rt || to != plain || to_rt != rt) FAIL("handlers without SA_RESTORER returning to %lx and %lx, not %lx and %lx",
                                                       (unsigned long)to, (unsigned long)to_rt, (unsigned long)plain, (unsigned long)rt);
#endif
  printf("sigreturn ok\n");

  if (mprotect((void *)vvar_lo, 4096, PROT_READ | PROT_WRITE) == 0 || errno != EACCES) FAIL("[vvar] made writable (errno %d)", errno);
  printf("vvar ok\n");

#if UINTPTR_MAX > 0xffffffff
  {  // a clock id's register with its upper half set (the ABI leaves it unspecified): MONOTONIC all the same
    typedef int (*wide_t)(long, struct ts64 *);
    volatile long id = 0x100000000L | CLOCK_MONOTONIC;
    struct ts64 v, sc;
    uint64_t lo = snow(CLOCK_MONOTONIC);
    if (((wide_t)(uintptr_t)vgettime)(id, &v) || syscall(NR_GETTIME, id, &sc)) FAIL("clock id with its upper half set refused");
    uint64_t hi = snow(CLOCK_MONOTONIC);
    if (NS(v) < lo || NS(v) > hi || NS(sc) < lo || NS(sc) > hi) FAIL("clock id with its upper half set: not MONOTONIC");
  }
#endif
  printf("clockid ok\n");

  // MADV_DONTNEED: the vDSO's pages read as they did and still run; [vvar] refused (Linux's VM_PFNMAP)
  if (madvise((void *)base, 4096, MADV_DONTNEED) || memcmp((void *)base, ELFMAG, SELFMAG) || !vnow(CLOCK_MONOTONIC))
    FAIL("the vdso after MADV_DONTNEED");
  if (madvise((void *)vvar_lo, 4096, MADV_DONTNEED) == 0 || errno != EINVAL) FAIL("[vvar] MADV_DONTNEED (errno %d)", errno);
  if (!vnow(CLOCK_REALTIME)) FAIL("clocks after [vvar] MADV_DONTNEED");
  printf("madvise ok\n");

  pid_t pid = fork();
  if (!pid) {
    uint64_t a = vnow(CLOCK_MONOTONIC), b = snow(CLOCK_MONOTONIC);
    _exit(a && b >= a ? 0 : 1);
  }
  int st;
  if (waitpid(pid, &st, 0) != pid || !WIFEXITED(st) || WEXITSTATUS(st)) FAIL("child's vdso: %#x", st);
  printf("fork ok\n");

  struct timespec t;  // libc's, a lot of them: through the vDSO, no system call (the host counts them)
  for (int i = 0; i < 200000; i++) clock_gettime(CLOCK_MONOTONIC, &t);
  printf("realtime %llu\n", (unsigned long long)vnow(CLOCK_REALTIME));
  return 0;
}
