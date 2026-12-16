// The vDSO (contrib/vdso) and its time data page ([vvar]). One page for the engine: a shared object every address
// space maps read-only, 16 KB below its vDSO. A thread keeps it following the Mac's clocks; the
// guest's clock_gettime and gettimeofday, through the vDSO or as system calls (vdso_now), read the same lines.
#include "vm.h"
#include <mach/mach_time.h>
#include "vdso_data.h"
#include "vdso_image.h"

#define REFRESH_NS 1000000000ull  // how often the lines are redrawn
#define STEP_NS 50000000ll        // an error past this is a step (the Mac's clock set, or a sleep), not drift

static sobj_t *vvar_obj;
static struct dkl_vvar *vvar;
static uint64_t nominal;           // ns per tick, 32.32: the counter's frequency
static pthread_mutex_t refresh_lock = PTHREAD_MUTEX_INITIALIZER;

// The counter a guest's CNTVCT_EL0 reads: under Hypervisor.framework the virtual counter, offset zero from
// mach_absolute_time (vcpu_hvf.c); the translator copies the instruction, so its guest reads this process's own
// counter, which need not be mach_absolute_time's (another base, another rate on some Macs).
static uint64_t counter(void) {
  if (!vcpu_translate) return mach_absolute_time();
  uint64_t v;
  __asm__ volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(v)::"memory");
  return v;
}

static uint64_t ns_of(int k) { return clock_gettime_nsec_np(k == DKL_VREAL ? CLOCK_REALTIME : CLOCK_MONOTONIC); }

// Redraw the lines through the Mac's clocks now. Each clock's new line starts where its old one is (no jump) and
// runs at the rate the Mac's clock had over the last interval, corrected to catch up its error by the next redraw;
// an error past STEP_NS is a step, taken at once (backwards only for the realtime clock).
static void refresh(void) {
  static uint64_t prev_c, prev_t[DKL_VCLOCKS];
  static int drawn;
  pthread_mutex_lock(&refresh_lock);
  uint64_t c[DKL_VCLOCKS + 1], t[DKL_VCLOCKS];
  c[0] = counter();
  for (int k = 0; k < DKL_VCLOCKS; k++) { t[k] = ns_of(k); c[k + 1] = counter(); }
  uint64_t anchor = c[DKL_VCLOCKS];
  struct dkl_vvar n = *vvar;
  n.cycle_last = anchor;
  for (int k = 0; k < DKL_VCLOCKS; k++) {
    // the Mac's clock at the anchor: its reading, carried from the middle of its bracket by the nominal rate
    uint64_t mid = c[k] + (c[k + 1] - c[k]) / 2;
    uint64_t truth = t[k] + (uint64_t)(((unsigned __int128)(anchor - mid) * nominal) >> 32);
    uint64_t mult = nominal;
    if (drawn && anchor > prev_c) {  // the rate it had, if a plausible one (not across a step or a sleep)
      uint64_t m = (uint64_t)(((unsigned __int128)(truth - prev_t[k]) << 32) / (anchor - prev_c));
      if (truth > prev_t[k] && m > nominal - nominal / 100 && m < nominal + nominal / 100) mult = m;
    }
    uint64_t at = drawn ? dkl_vclock_ns(&vvar->clock[k], anchor - vvar->cycle_last) : truth;
    int64_t err = (int64_t)(truth - at);
    if (!drawn || err > STEP_NS || (err < -STEP_NS && k == DKL_VREAL)) at = truth;
    else if (err >= -STEP_NS) {
      __int128 fix = ((__int128)err << 32) / (__int128)(((unsigned __int128)REFRESH_NS << 32) / nominal);
      __int128 nm = (__int128)mult + fix;
      mult = nm < (__int128)(nominal / 2) ? nominal / 2 : nm > (__int128)nominal * 2 ? nominal * 2 : (uint64_t)nm;
    }  // (a monotonic line far ahead of the Mac's clock keeps its place and rate until the clock catches up)
    n.clock[k] = (struct dkl_vclock){at, mult};
    prev_t[k] = truth;
  }
  prev_c = anchor;
  drawn = 1;
  uint32_t s = vvar->seq;
  __atomic_store_n(&vvar->seq, s + 1, __ATOMIC_RELAXED);
  __atomic_thread_fence(__ATOMIC_RELEASE);
  vvar->cycle_last = n.cycle_last;
  memcpy(vvar->clock, n.clock, sizeof n.clock);
  __atomic_store_n(&vvar->seq, s + 2, __ATOMIC_RELEASE);
  pthread_mutex_unlock(&refresh_lock);
}

static void *refresher(void *arg) {
  (void)arg;
  pthread_setname_np("dockless vdso clock");
  for (;;) {
    struct timespec ts = {REFRESH_NS / 1000000000, REFRESH_NS % 1000000000};
    nanosleep(&ts, NULL);
    refresh();
  }
  return NULL;
}

static void init(void) {
  vvar_obj = sobj_anon();
  uint64_t pa = sobj_chunk(vvar_obj, 0);  // (zeroed: a fresh chunk)
  vvar = pa_host(pa);
  memset(vvar, 0, CH);
  uint64_t frq;
  __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(frq));
  if (vcpu_translate) nominal = (uint64_t)(((unsigned __int128)1000000000 << 32) / (frq ? frq : 24000000));
  else {
    mach_timebase_info_data_t tb;
    mach_timebase_info(&tb);
    nominal = (uint64_t)(((unsigned __int128)tb.numer << 32) / tb.denom);
  }
  // FEX's TSCScale (FEXCore's Core.cpp, SmallTSCScale on): this process's counter frequency doubled until 1 GHz
  for (uint64_t f = frq; f && f < 1000000000; f <<= 1) vvar->tsc_shift++;
  refresh();
  pthread_t th;
  pthread_attr_t a;
  pthread_attr_init(&a);
  pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
  if (pthread_create(&th, &a, refresher, NULL)) DIE("vdso clock thread: %s", strerror(errno));
  pthread_attr_destroy(&a);
}
static pthread_once_t once = PTHREAD_ONCE_INIT;

// A Linux clock the data page answers, now, in ns: 0, or -EINVAL for one it does not (the caller asks the Mac)
int vdso_now(int64_t id, uint64_t *ns) {
  int k = dkl_vclock_of(id);
  if (k < 0) return -EINVAL;
  pthread_once(&once, init);
  for (;;) {
    uint32_t s = __atomic_load_n(&vvar->seq, __ATOMIC_ACQUIRE);
    if (s & 1) continue;
    struct dkl_vclock c = vvar->clock[k];
    uint64_t d = counter() - vvar->cycle_last;
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    if (__atomic_load_n(&vvar->seq, __ATOMIC_RELAXED) == s) { *ns = dkl_vclock_ns(&c, d); return 0; }
  }
}

// each kind of address space's vDSO, by its pages' VMA_* kind
static int kind_of(const mm_t *m) { return m->x86 == X86_32 ? VMA_VDSO_I386 : m->x86 ? VMA_VDSO_X86 : VMA_VDSO; }
static const unsigned char *image(int kind, size_t *size) {
  if (kind == VMA_VDSO_I386) { *size = sizeof vdso_i386; return vdso_i386; }
  if (kind == VMA_VDSO_X86) { *size = sizeof vdso_x86_64; return vdso_x86_64; }
  *size = sizeof vdso_arm64;
  return vdso_arm64;
}

// The vDSO and its data page into a new address space, below the others (Linux's place for it): its ELF
// header's address (AT_SYSINFO_EHDR), or -ENOMEM
int64_t vdso_map(mm_t *m) {
  pthread_once(&once, init);
  int kind = kind_of(m);
  size_t size;
  image(kind, &size);
  uint64_t len = CH + PG_ROUND(size);
  uint64_t gap = vma_gap(m, len + CH - PG);  // (room to put the data page on a chunk boundary, its object's phase)
  if (!gap) return -ENOMEM;
  uint64_t at = (gap + CH - 1) & ~(CH - 1);
  pthread_mutex_lock(&m->lock);
  sobj_get(vvar_obj);
  vma_add_obj(m, at, at + CH, PROT_READ, vvar_obj, 0, 0);
  vma_find(m, at)->special = VMA_VVAR;
  vma_add(m, at + CH, at + len, PROT_READ | PROT_EXEC, MAP_PRIVATE, -1, 0, 0);
  vma_find(m, at + CH)->special = kind;
  m->vdso = at + CH;
  pthread_mutex_unlock(&m->lock);
  return (int64_t)m->vdso;
}

// a vDSO page's contents, rel bytes into it (mm.c's page_init)
void vdso_page(int special, uint64_t rel, void *page) {
  size_t size;
  const unsigned char *img = image(special, &size);
  if (rel < size) memcpy(page, img + rel, size - rel < PG ? size - rel : PG);
}

// where a handler without SA_RESTORER returns: arm64's __kernel_rt_sigreturn; i386's, or its __kernel_sigreturn
// for a handler without SA_SIGINFO (its frame has the signal number on top, which the stub pops)
uint64_t vdso_sigreturn(mm_t *m, int siginfo) {
  if (m->x86 == X86_32) return m->vdso + (siginfo ? VDSO_I386_RT_SIGRETURN : VDSO_I386_SIGRETURN);
  return m->vdso + VDSO_ARM64_SIGRETURN;
}

// i386's system call entry, __kernel_vsyscall (AT_SYSINFO)
uint64_t vdso_vsyscall(mm_t *m) { return m->vdso + VDSO_I386_VSYSCALL; }
