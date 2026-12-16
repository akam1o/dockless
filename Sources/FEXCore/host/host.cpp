#include "SwiftPM.h"
#include "fex_host.h"
#include "DarwinFeatures.h"
#include <FEXCore/Config/Config.h>
#include <FEXCore/Core/Context.h>
#include <FEXCore/Core/HostFeatures.h>
#include <FEXCore/Core/SignalDelegator.h>
#include <FEXCore/Core/X86Enums.h>
#include <FEXCore/Debug/InternalThreadState.h>
#include <FEXCore/HLE/SyscallHandler.h>
#include <FEXCore/Utils/LogManager.h>
#include <Hypervisor/hv_vcpu_config.h>
#include <algorithm>
#include <bit>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <malloc/malloc.h>
#include <memory>
#include <mutex>
#include <set>
#include <sys/mman.h>
#include <sys/sysctl.h>
#include <unistd.h>
#include <vector>

#include "Interface/Context/Context.h"
#include "Interface/Core/CPUBackend.h"
#include "Interface/Core/Dispatcher/Dispatcher.h"
#include "Interface/Core/Frontend.h"
#include "Interface/Core/JIT/DebugData.h"
#include <libkern/OSCacheControl.h>
#include <unordered_map>
#include <unordered_set>

using U = uint64_t;
using Context = FEXCore::Context::Context;
using Thread = FEXCore::Core::InternalThreadState;
using CPU = FEXCore::Core::CPUState;
using namespace FEXCore::X86State;
constexpr U page = 4096;
using Frame = FEXCore::Core::CpuStateFrame;
using Impl = FEXCore::Context::ContextImpl;
constexpr U chunk = FEX_CHUNK, dispatcher = FEX_BASE, vectors = dispatcher + 0x40000;
constexpr U segments = vectors + 0x10000, code = segments + 0x10000, tasks = dispatcher + (1ULL << 30);
// Frame, lookup table, guard and five chunks of spill stack.
constexpr U table_chunks = 16, stack_chunk = 2 + table_chunks, stride = (stack_chunk + 5) * chunk;
constexpr U arena = 1ULL << 27; // B imm26 reaches every instruction in this span.
static_assert(code + arena <= tasks);
static_assert(sizeof(Frame) <= FEXCore::Core::GuestPollOffset);
static_assert(FEXCore::Core::GuestPollOffset == chunk - page);
struct Link { U target, rip; };
struct CacheSet { Link ways[4]; };
static_assert(sizeof(CacheSet) == 64);
constexpr U per_chunk = chunk / sizeof(CacheSet);
static_assert(std::has_single_bit(per_chunk * table_chunks));
struct fex_thread {
  fex_context *owner;
  Thread *jit;
  Frame *frame;
  CacheSet *table[table_chunks];
  U base, number;
  CPU::gdt_segment *gdt = nullptr;  // host alias of this thread's i386 GDT
  U watch_seq = 0;
  bool active = false;
  size_t chunks = 1;
  size_t fills = 0;
  U *poll() { return reinterpret_cast<U *>(reinterpret_cast<uint8_t *>(frame) + FEXCore::Core::GuestPollOffset); }
  CPU &cpu() { return frame->State; }
  void map_table(mm *space, size_t n) {
    chunks = n;
    for (size_t i = 0; i < n; ++i)
      table[i] = static_cast<CacheSet *>(fex_map(space, base + (1 + i) * chunk, PROT_READ));
    clear();
    cpu().L1Pointer = base + chunk;
    cpu().L1Mask = (chunks * per_chunk - 1) * sizeof(CacheSet);
  }
  // Only refill while this task is stopped. Other tasks can invalidate
  // entries while it runs, but only by clearing the aligned target word.
  CacheSet &bucket(U pc) {
    U index = (pc ^ (pc >> 12)) & (chunks * per_chunk - 1);
    return table[index / per_chunk][index % per_chunk];
  }
  void insert(U pc, U entry) {
    auto &ways = bucket(pc).ways;
    size_t i = 0;
    while (i + 1 < std::size(ways) && ways[i].target && ways[i].rip != pc) ++i;
    while (i) {
      ways[i] = ways[i - 1];
      --i;
    }
    ways[0] = {entry, pc};
  }
  void clear() {
    for (size_t i = 0; i < chunks; ++i) memset(table[i], 0, chunk);
  }
};

// Nested timings under the mm lock, summed over address spaces. Keep
// distinct RIPs per mm even across invalidation and arena reuse.
struct Sample {
  U count{}, ns{};
  void add(U start) {
    if (!vm_stats) return;
    __atomic_fetch_add(&ns, clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start, __ATOMIC_RELAXED);
    __atomic_fetch_add(&count, 1, __ATOMIC_RELAXED);
  }
  void print(const char *name) const {
    fprintf(stderr, "[dockless] FEX %s %llu %.3f ms\n", name, count, ns / 1e6);
  }
};
static U start_time() { return vm_stats ? clock_gettime_nsec_np(CLOCK_UPTIME_RAW) : 0; }
static Sample misses, hits, reused, compiles, polls, resets, invalidations;
static U distinct, retired;
static void translation_stats();
void fex_print_stats() {
  misses.print("miss");
  hits.print("host hit");
  reused.print("reuse");
  translation_stats();
  compiles.print("compile");
  polls.print("poll");
  resets.print("reset");
  invalidations.print("invalidate");
  fprintf(stderr, "[dockless] FEX distinct %llu retired %llu\n", distinct, retired);
}

// The mm lock keeps a fetched page mapped for the duration of one compile.
// Cache its host alias for the decoder's individual byte reads.
struct DecodePage {
  mm *space;
  U base{};
  const uint8_t *bytes{};
  int writable{};
  bool crossed{}, watched{};
  U low{page}, high{};
  bool load(U pc) {
    if (bytes && pc - base < page) return true;
    if (bytes) crossed = true;
    base = pc & ~(page - 1);
    bytes = fex_fetch(space, base, &writable);
    return bytes != nullptr;
  }
};
static thread_local DecodePage decoding;
bool fex_watched_code() { return decoding.watched && !decoding.crossed; }
static uint8_t fetch(U va, U) {
  if (!decoding.load(va)) return 0;
  U off = va - decoding.base;
  decoding.low = std::min(decoding.low, off);
  decoding.high = std::max(decoding.high, off + 1);
  return decoding.bytes[off];
}
struct Calls final : FEXCore::HLE::SyscallHandler {
  void HandleSyscall(Frame *) override { std::abort(); } // never execute on the host
  FEXCore::HLE::ExecutableRangeInfo QueryGuestExecutableRange(Thread *, U pc) override {
    if (!decoding.load(pc)) return {};
    return {decoding.base, page, bool(decoding.writable)};
  }
  std::optional<FEXCore::ExecutableFileSectionInfo> LookupExecutableFileSection(Thread *, U) override {
    return std::nullopt;
  }
};

struct Exit { U rip, site; };
struct Block {
  U entry, end;
  std::vector<Exit> exits;
};
struct FaultPC { U arm, rip; };
struct CacheRange { U lines, start; };
constexpr size_t max_ranges = (page - 16) / sizeof(CacheRange) - 1; // leave a zero terminator
struct fex_context {
  mm *space;
  bool compat;
  Calls calls;
  FEXCore::SignalDelegator signals{};
  CPU::gdt_segment gdt[8192]{};
  decltype(Context::CreateNewContext(FEXCore::HostFeatures{})) ctx;
  std::vector<fex_thread *> live;
  std::vector<U> free_slots;
  std::unordered_map<U, Block> blocks;
  std::unordered_map<U, std::vector<U>> incoming; // target RIP -> branch sites, including unresolved ones
  std::vector<FaultPC> fault_pc; // appended in Arm PC order
  std::vector<CacheRange> patches;
  pthread_cond_t ready = PTHREAD_COND_INITIALIZER;
  size_t active = 0;
  bool draining = false;
  bool stress = getenv("DKL_TEST_FEX_RESET") != nullptr;
  std::unordered_set<U> compiled; // stats only, across resets
  std::set<U> translated_pages; // conservative until the arena is reset
  U reset_count = 0, reset_start = 0;
  U next_code = code, next_task = tasks;
  U task_size() const { return stride + (compat ? sizeof gdt : 0); }
  Impl *core() { return static_cast<Impl *>(ctx.get()); }

  // mm.lock protects admission and retirement. Only a restart from the
  // dispatcher (or destruction) releases a task's reference to the arena.
  void reset() {
    if (!draining) reset_start = start_time();
    if (active) {
      draining = true;
      for (auto t : live) if (t->active) fex_poll(t);
      return;
    }
    for (auto t : live) t->clear();
    incoming.clear();
    blocks.clear();
    translated_pages.clear();
    fault_pc.clear();
    patches.clear();
    resets.add(reset_start);
    if (stress || vm_stats)
      fprintf(stderr, "[dockless] %llu translated bytes, FEX reset %llu\n", next_code - code, ++reset_count);
    next_code = code;
    if (draining) {
      draining = false;
      pthread_cond_broadcast(&ready);
    }
  }

  void leave(fex_thread *t) {
    if (!t->active) return;
    t->active = false;
    --active;
    if (!active && draining) reset();
  }

  static uint32_t branch(U site, U target) {
    return 0x14000000u | (((target - site) >> 2) & 0x03ffffffu);
  }

  void patch(U site, U target) {
    U off = site % chunk;
    auto dest = static_cast<uint32_t *>(fex_map(space, site - off, PROT_READ | PROT_EXEC)) + off / 4;
    __atomic_store_n(dest, branch(site, target), __ATOMIC_RELEASE);
    sys_icache_invalidate(dest, sizeof *dest);
    // Also synchronize the guest alias on the next dispatcher entry. Bound
    // the list even for a single munmap affecting many thousands of exits.
    U line = site & ~63ULL;
    if (patches.size() < max_ranges) {
      patches.push_back({1, line});
    } else {
      auto &last = patches.back();
      U end = std::max(last.start + last.lines * 64, line + 64);
      last.start = std::min(last.start, line);
      last.lines = (end - last.start) / 64;
    }
  }

  void publish(U va, const void *source, size_t n, int prot) {
    auto p = static_cast<const uint8_t *>(source);
    while (n) {
      size_t off = va % chunk, part = std::min(n, size_t(chunk - off));
      auto dest = static_cast<uint8_t *>(fex_map(space, va - off, prot)) + off;
      memcpy(dest, p, part);
      if (prot & PROT_EXEC) sys_icache_invalidate(dest, part);
      n -= part;
      p += part;
      va += part;
    }
  }
};

// Read the configuration used by hv_vcpu_create(..., nullptr). FEX owns
// the register fields and the mapping to JIT and x86 CPUID capabilities.
struct GuestCPU final : FEX::CPUFeatures {
  FEXCore::HostFeatures host{};
  FEXCore::CPUID::ARMFeatureRegisters registers{};

  GuestCPU() {
    auto config = hv_vcpu_config_create();
    auto read = [config](hv_feature_reg_t reg, FeatureReg &dest) {
      uint64_t value;
      if (hv_vcpu_config_get_feature_reg(config, reg, &value) == HV_SUCCESS) dest.SetReg(value);
    };
    read(HV_FEATURE_REG_ID_AA64ISAR0_EL1, ISAR0);
    read(HV_FEATURE_REG_ID_AA64ISAR1_EL1, ISAR1);
    read(HV_FEATURE_REG_ID_AA64MMFR0_EL1, MMFR0);
    read(HV_FEATURE_REG_ID_AA64MMFR1_EL1, MMFR1);
    read(HV_FEATURE_REG_ID_AA64MMFR2_EL1, MMFR2);
    read(HV_FEATURE_REG_ID_AA64PFR0_EL1, PFR0);
    read(HV_FEATURE_REG_ID_AA64PFR1_EL1, PFR1);
    read(HV_FEATURE_REG_DCZID_EL0, DCZID);
#if __MAC_OS_X_VERSION_MAX_ALLOWED >= 270000
    if (__builtin_available(macOS 27.0, *)) {
      read(HV_FEATURE_REG_ID_AA64ISAR2_EL1, ISAR2);
      read(HV_FEATURE_REG_ID_AA64PFR2_EL1, PFR2);
      read(HV_FEATURE_REG_ID_AA64MMFR3_EL1, MMFR3);
    }
#endif
    os_release(config);
    // No SVE register state in the engine. Leave ZFR0 and SVEVL zero.
    FillFeatureFlags();
    uint64_t line{};
    size_t size = sizeof(line);
    if (sysctlbyname("hw.cachelinesize", &line, &size, nullptr, 0) != 0 || !std::has_single_bit(line) || line < 4)
      line = 64;
    uint64_t ctr = uint64_t(std::countr_zero(line) - 2) << 16;
    registers = GetCPUIDFeatureRegisters(ctr);
    host.ProcessFeatures.HostType = FEXCore::HostFeatures::HostTypeEnum::Linux;
    host.ProcessFeatures.Is64BitMode = true;
    host.CPUMIDRs.push_back(0);
    host.ProcessPID = getpid();
    host.GuestFetch = fetch;
    // SCTLR_EL1.UCI and DZE are enabled in vcpu_create.
    FEX::FetchHostFeatures(*this, host, true, ctr, 0);
  }
};

static void configure() {
  LogMan::Msg::InstallHandler([](LogMan::DebugLevels, const char *msg) { fprintf(stderr, "FEX %s\n", msg); });
  LogMan::Throw::InstallHandler([](const char *msg) { fprintf(stderr, "FEX fatal %s\n", msg); });
  using namespace FEXCore::Config;
  Initialize();
  ReloadMetaLayer();
  Set(CONFIG_IS64BIT_MODE, "1");
  Set(CONFIG_TSOENABLED, "0");
  Set(CONFIG_VECTORTSOENABLED, "0");
  Set(CONFIG_MEMCPYSETTSOENABLED, "0");
  Set(CONFIG_SMCCHECKS, "0");
  Set(CONFIG_MULTIBLOCK, "1");
  Set(CONFIG_MAXINST, "32");
  Set(CONFIG_DISKCACHE, "0");
}

extern "C" char dkl_x86_cpuinfo[4096];
struct Flag {
  uint32_t leaf;
  char reg;  // 'c', 'd', 'b' (CPUID's ecx, edx, ebx)
  int bit;
  const char* name;
};
constexpr Flag FLAGS[] = {
  {1, 'd', 0, "fpu"},       {1, 'd', 1, "vme"},          {1, 'd', 2, "de"},          {1, 'd', 3, "pse"},          {1, 'd', 4, "tsc"},
  {1, 'd', 5, "msr"},       {1, 'd', 6, "pae"},          {1, 'd', 7, "mce"},         {1, 'd', 8, "cx8"},          {1, 'd', 9, "apic"},
  {1, 'd', 11, "sep"},      {1, 'd', 12, "mtrr"},        {1, 'd', 13, "pge"},        {1, 'd', 14, "mca"},         {1, 'd', 15, "cmov"},
  {1, 'd', 16, "pat"},      {1, 'd', 17, "pse36"},       {1, 'd', 19, "clflush"},    {1, 'd', 23, "mmx"},         {1, 'd', 24, "fxsr"},
  {1, 'd', 25, "sse"},      {1, 'd', 26, "sse2"},        {1, 'd', 28, "ht"},         {0x80000001, 'd', 11, "syscall"},
  {0x80000001, 'd', 20, "nx"}, {0x80000001, 'd', 26, "pdpe1gb"}, {0x80000001, 'd', 27, "rdtscp"}, {0x80000001, 'd', 29, "lm"},
  {1, 'c', 0, "pni"},       {1, 'c', 1, "pclmulqdq"},    {1, 'c', 3, "monitor"},     {1, 'c', 9, "ssse3"},        {1, 'c', 12, "fma"},
  {1, 'c', 13, "cx16"},     {1, 'c', 19, "sse4_1"},      {1, 'c', 20, "sse4_2"},     {1, 'c', 22, "movbe"},       {1, 'c', 23, "popcnt"},
  {1, 'c', 25, "aes"},      {1, 'c', 26, "xsave"},       {1, 'c', 28, "avx"},        {1, 'c', 29, "f16c"},        {1, 'c', 30, "rdrand"},
  {1, 'c', 31, "hypervisor"}, {0x80000001, 'c', 0, "lahf_lm"}, {0x80000001, 'c', 5, "abm"}, {0x80000001, 'c', 6, "sse4a"},
  {0x80000001, 'c', 8, "3dnowprefetch"}, {7, 'b', 0, "fsgsbase"}, {7, 'b', 3, "bmi1"}, {7, 'b', 5, "avx2"}, {7, 'b', 8, "bmi2"},
  {7, 'b', 9, "erms"},      {7, 'b', 18, "rdseed"},      {7, 'b', 19, "adx"},        {7, 'b', 23, "clflushopt"},  {7, 'b', 24, "clwb"},
  {7, 'b', 29, "sha_ni"},   {7, 'c', 9, "vaes"},         {7, 'c', 10, "vpclmulqdq"}, {7, 'c', 22, "rdpid"},       {7, 'd', 4, "fsrm"},
};
static void tell_cpuinfo(Context *ctx) {
  auto id = [ctx](uint32_t f, uint32_t l = 0) { return ctx->RunCPUIDFunction(f, l); };
  auto r0 = id(0), r1 = id(1);
  char vendor[13] = {0}, model[49] = {0};
  memcpy(vendor, &r0.ebx, 4);
  memcpy(vendor + 4, &r0.edx, 4);
  memcpy(vendor + 8, &r0.ecx, 4);
  if (id(0x80000000).eax >= 0x80000004) {
    for (uint32_t k = 0; k < 3; k++) {
      auto r = id(0x80000002 + k);
      memcpy(model + 16 * k, &r, 16);
    }
  }
  const char* name = model;
  while (*name == ' ') name++;
  uint32_t family = (r1.eax >> 8) & 0xf, mdl = (r1.eax >> 4) & 0xf, stepping = r1.eax & 0xf;
  if (family == 0xf) family += (r1.eax >> 20) & 0xff;
  if (family >= 6) mdl |= ((r1.eax >> 16) & 0xf) << 4;
  char flags[1024] = "";
  for (const auto& f : FLAGS) {
    if (f.leaf == 7 && r0.eax < 7) continue;
    auto r = id(f.leaf, 0);
    uint32_t v = f.reg == 'c' ? r.ecx : f.reg == 'd' ? r.edx : r.ebx;
    if (v >> f.bit & 1) {
      if (flags[0]) strlcat(flags, " ", sizeof flags);
      strlcat(flags, f.name, sizeof flags);
    }
  }
  char text[2048];
  int n = snprintf(text, sizeof text,
                   "vendor_id\t: %s\ncpu family\t: %u\nmodel\t\t: %u\nmodel name\t: %s\nstepping\t: %u\ncpu MHz\t\t: 3000.000\n"
                   "fpu\t\t: yes\nfpu_exception\t: yes\ncpuid level\t: %u\nwp\t\t: yes\nflags\t\t: %s\nbogomips\t: 6000.00\n"
                   "clflush size\t: 64\ncache_alignment\t: 64\naddress sizes\t: 48 bits physical, 48 bits virtual\npower management:\n",
                   vendor, family, mdl, name, stepping, r0.eax, flags);
  if (n > 0) strlcpy(dkl_x86_cpuinfo, text, 4096);
}

fex_context *fex_create(mm *m, int compat) {
  static std::once_flag once;
  std::call_once(once, configure);
  auto c = new fex_context{};
  c->space = m;
  c->compat = compat;
  static const GuestCPU cpu;
  auto features = cpu.host;
  features.ProcessFeatures.Is64BitMode = !compat;
  c->ctx = Context::CreateNewContext(features);
  // The process-wide option stays constant. Different address spaces can
  // compile 32- and 64-bit code concurrently, including on opposite sides of exec.
  if (compat) {
    FEXCore::Config::Value<bool> &mode = c->core()->Config.Is64BitMode;
    mode = false;
    c->core()->Config.VirtualMemSize = 1ULL << 32;
  }
  c->ctx->SetCPUIDHostFeatures(cpu.registers);
  c->ctx->SetHardwareTSOSupport(true);
  c->ctx->SetSignalDelegator(&c->signals);
  c->ctx->SetSyscallHandler(&c->calls);
  if (!c->ctx->InitCore()) std::abort();
  static std::once_flag cpuinfo;
  std::call_once(cpuinfo, tell_cpuinfo, c->ctx.get());
  auto &d = *c->core()->Dispatcher;
  if (d.GuestSize() > vectors - dispatcher) std::abort();
  c->publish(dispatcher, reinterpret_cast<void *>(d.GuestStart()), d.GuestSize(), PROT_READ | PROT_EXEC);
  auto cs = &c->gdt[compat ? 4 : CPU::DEFAULT_USER_CS];
  CPU::SetGDTLimit(cs, 0xfffff);
  cs->L = !compat;
  if (compat) {
    cs->D = cs->G = cs->P = cs->S = 1;
    cs->DPL = 3;
    cs->Type = 11;
    c->gdt[5] = *cs;
    c->gdt[5].Type = 3;
  }
  c->publish(segments, c->gdt, sizeof c->gdt, PROT_READ);
  return c;
}

void fex_destroy(fex_context *c) {
  if (c) pthread_cond_destroy(&c->ready);
  delete c;
}

void fex_enter(fex_thread *t, pthread_mutex_t *lock) {
  if (t->active) return; // resume a helper, retried fault or interrupted instruction
  auto c = t->owner;
  pthread_mutex_lock(lock);
  while (c->draining) pthread_cond_wait(&c->ready, lock);
  auto ranges = reinterpret_cast<CacheRange *>(t->poll() + 2);
  *std::copy(c->patches.begin(), c->patches.end(), ranges) = {};
  c->patches.clear();
  t->active = true;
  ++c->active;
  pthread_mutex_unlock(lock);
}

static void resume(fex_thread *t, regs_t *r) {
  t->owner->leave(t);
  r->x[0] = 0; // no new code to synchronize
  r->pc = dispatcher;
  r->x[28] = t->base;
  r->sp = t->base + stride;
}

fex_thread *fex_start(fex_context *c, regs_t *r, fex_thread *parent, U flags, U sp, U tls) {
  FEXCore::Allocator::InitializeThread();
  auto jit = c->ctx->CreateThread(nullptr);
  auto &host = *jit->CurrentFrame;
  host.State.segment_arrays[0] = host.State.segment_arrays[1] = c->gdt;
  host.State.cs_idx = c->compat ? 0x23 : CPU::DEFAULT_USER_CS << 3;
  if (c->compat) host.State.ds_idx = host.State.es_idx = host.State.ss_idx = 0x2b;
  U base;
  if (c->free_slots.empty()) {
    base = c->next_task;
    c->next_task += c->task_size();
  } else {
    base = c->free_slots.back();
    c->free_slots.pop_back();
  }
  auto frame = static_cast<Frame *>(fex_map_frame(c->space, base));
  auto t = new fex_thread{c, jit, frame, {}, base, 0};
  // Leave a guard below the spill stack.
  for (U i = stack_chunk; i < stride / chunk; i++)
    memset(fex_map(c->space, base + i * chunk, PROT_READ | PROT_WRITE), 0, chunk);
  *t->poll() = 0;
  new (frame) Frame{};
  auto &s = frame->State;
  memcpy(&s, parent ? &parent->cpu() : &host.State, sizeof s);
  if (parent) {
    s.gregs[REG_RAX] = 0;
    if (sp) s.gregs[REG_RSP] = sp;
    if ((flags & 0x80000) && !c->compat) s.fs_cached = tls;
  } else {
    s.rip = r->pc;
    s.gregs[REG_RSP] = r->sp;
  }
  t->map_table(c->space, 1);
  s.callret_sp = 0;
  s.segment_arrays[0] = s.segment_arrays[1] = reinterpret_cast<CPU::gdt_segment *>(segments);
  if (c->compat) {
    // mov %ax,%gs loads the base from this table in generated code. Keep
    // all 8192 selector offsets clear of other tasks, even invalid ones.
    t->gdt = static_cast<CPU::gdt_segment *>(fex_map(c->space, base + stride, PROT_READ));
    memcpy(t->gdt, parent ? parent->gdt : c->gdt, chunk);
    s.segment_arrays[0] = reinterpret_cast<CPU::gdt_segment *>(base + stride);
  }
  auto &p = frame->Pointers;
  auto &hp = host.Pointers;
  auto &d = *c->core()->Dispatcher;
  auto relocate = [&](U ptr) { return ptr ? ptr - d.GuestStart() + dispatcher : 0; };
#define RELOC(field) p.field = relocate(hp.field)
  RELOC(DispatcherLoopTop);
  RELOC(DispatcherLoopTopFillSRA);
  RELOC(ThreadDispatchSyscallHandler);
  RELOC(ThreadDispatchCPUIDHandler);
  RELOC(ThreadDispatchRemoveCodeEntry);
  RELOC(GuestSignal_SynchronousFault);
  RELOC(F64SinHandler);
  RELOC(F64CosHandler);
  RELOC(F64TanHandler);
  RELOC(F64F2XM1Handler);
  RELOC(F64ScaleHandler);
  RELOC(F64AtanHandler);
  RELOC(F64FYL2XHandler);
  RELOC(F64FYL2XP1Handler);
  RELOC(F64FPREMHandler);
  RELOC(F64FPREM1Handler);
#undef RELOC
  for (size_t i = 0; i < std::size(p.FallbackHandlerPointers); i++) {
    auto &f = hp.FallbackHandlerPointers[i];
    p.FallbackHandlerPointers[i] = {relocate(f.ABIHandler), i};
  }
  memcpy(p.NamedVectorConstants, hp.NamedVectorConstants, sizeof p.NamedVectorConstants);
  for (size_t i = 0; i < std::size(p.NamedVectorConstantPointers); i++)
    p.NamedVectorConstantPointers[i] = base + offsetof(Frame, Pointers.NamedVectorConstants) + i * 16;
  for (size_t i = 0; i < std::size(p.IndexedNamedVectorConstantPointers); i++) {
    using namespace FEXCore::IR;
    size_t count = i == INDEXED_NAMED_VECTOR_DPPS_MASK ? 16 : i == INDEXED_NAMED_VECTOR_DPPD_MASK ? 4 : 256;
    p.IndexedNamedVectorConstantPointers[i] = vectors + i * page;
    if (base == tasks && c->next_task == tasks + c->task_size())
      c->publish(vectors + i * page, reinterpret_cast<void *>(hp.IndexedNamedVectorConstantPointers[i]), count * 16, PROT_READ);
  }
  c->live.push_back(t);
  resume(t, r);
  return t;
}

void fex_stop(fex_thread *t) {
  auto c = t->owner;
  c->leave(t);
  std::erase(c->live, t);
  c->free_slots.push_back(t->base);
  c->ctx->DestroyThread(t->jit);
  delete t;
}

void fex_invalidate(fex_context *c, U begin, U end) {
  if (!c || begin >= end) return;
  U start = start_time();
  // Most mapping changes touch only data. Rule them out without
  // scanning the entire block map. A stale page can only cost a scan.
  auto first = c->translated_pages.lower_bound(begin & ~(page - 1));
  if (first == c->translated_pages.end() || *first >= end) {
    invalidations.add(start);
    return;
  }
  // A retired source may still be running. Disconnect its exits too, so
  // it cannot keep looping through a retired target or be linked again.
  auto removed = std::erase_if(c->blocks, [&](const auto &i) {
    if (i.first >= end || i.second.end <= begin) return false;
    if (auto in = c->incoming.find(i.first); in != c->incoming.end())
      for (U site : in->second) c->patch(site, site + 4);
    for (auto [rip, site] : i.second.exits) {
      auto in = c->incoming.find(rip);
      std::erase(in->second, site);
      if (in->second.empty()) c->incoming.erase(in);
      c->patch(site, site + 4);
    }
    for (auto t : c->live) {
      for (auto &link : t->bucket(i.first).ways)
        if (link.rip == i.first) __atomic_store_n(&link.target, 0, __ATOMIC_RELEASE);
    }
    return true;
  });
  if (vm_stats) __atomic_fetch_add(&retired, removed, __ATOMIC_RELAXED);
  invalidations.add(start);
}

// Share immutable, unlinked translations across guest fork/exec in this host
// process. No guest mappings, compiler pointers or patched branches survive.
// A single read-only page makes every decoder byte and range query verifiable.
struct Translation {
  U pc, end, entry, low;
  bool compat;
  std::vector<uint8_t> input, arm;
  std::vector<FEXCore::Core::DebugData::DirectExit> exits;
  std::vector<FEXCore::Core::DebugDataGuestOpcode> ops;
};
struct TranslationSlot {
  std::unique_ptr<Translation> block;
  static TranslationSlot slots[16384];
  static std::mutex locks[64];
  std::mutex &mutex() { return locks[(this - slots) % std::size(locks)]; }
  static TranslationSlot &at(U pc) {
    return slots[(pc ^ (pc >> 14) ^ (pc >> 28)) % std::size(slots)];
  }
  // Keep the first block in each slot. An executable larger than the
  // cache would otherwise evict its own startup code on every launch.
  const Translation *get() {
    std::lock_guard guard(mutex());
    return block.get();
  }
  void save(bool compat, U pc, U end, U entry, uint8_t *arm, U size, const FEXCore::Core::DebugData &debug) {
    auto &d = decoding;
    if (d.crossed || d.writable || d.low >= d.high || end > d.base + page) return;
    auto &exits = debug.DirectExits;
    auto &ops = debug.GuestOpcodes;
    if (size + d.high - d.low + exits.size() * sizeof(exits[0]) + ops.size() * sizeof(ops[0]) > 2048) return;
    auto copy = std::unique_ptr<Translation>(new Translation{
      pc, end, entry, d.low, compat, {d.bytes + d.low, d.bytes + d.high}, {arm, arm + size},
      {exits.begin(), exits.end()}, {ops.begin(), ops.end()}});
    std::lock_guard guard(mutex());
    if (!block) block.swap(copy);
  }
};

TranslationSlot TranslationSlot::slots[16384];
std::mutex TranslationSlot::locks[64];

static void translation_stats() {
  U count = 0, bytes = sizeof(TranslationSlot::slots) + sizeof(TranslationSlot::locks);
  for (auto &slot : TranslationSlot::slots) {
    std::lock_guard guard(slot.mutex());
    if (auto *b = slot.block.get()) {
      ++count;
      bytes += malloc_size(b) + malloc_size(b->input.data()) + malloc_size(b->arm.data());
      if (!b->exits.empty()) bytes += malloc_size(b->exits.data());
      if (!b->ops.empty()) bytes += malloc_size(b->ops.data());
    }
  }
  fprintf(stderr, "[dockless] FEX cache %llu blocks %llu bytes\n", count, bytes);
}

static int lookup(fex_thread *t, regs_t *r) {
  auto c = t->owner;
  if (c->draining) return 0;
  U start = start_time();
  U pc = t->cpu().rip;
  auto it = c->blocks.find(pc);
  if (it == c->blocks.end()) {
    decoding = {c->space};
    if (!decoding.load(pc)) return 11;
    if (decoding.writable) {
      int watch = fex_watch(c->space, pc, &t->watch_seq);
      if (watch < 0) return 0;
      decoding.watched = watch != 0;
    }
    auto publish = [&](U end, U offset, uint8_t *arm, U size, const auto &exits, const auto &ops) {
      // Even a single block larger than the test threshold can make progress.
      U limit = c->stress ? 64 * 1024 : arena;
      if (c->next_code != code && c->next_code - code + size > limit) {
        c->reset();
        if (c->draining) return; // retry from RIP after the last task leaves
      }
      U dest = c->next_code;
      U target = dest + offset;
      it = c->blocks.emplace(pc, Block{target, end, {}}).first;
      for (U addr = pc & ~(page - 1); addr < it->second.end; addr += page)
        c->translated_pages.insert(addr);
      // Resolve backward and self links in the private copy. No other vCPU
      // can enter this block until publication and cache maintenance finish.
      for (auto [rip, off] : exits) {
        U site = dest + off;
        it->second.exits.push_back({rip, site});
        if (auto to = c->blocks.find(rip); to != c->blocks.end()) {
          uint32_t insn = fex_context::branch(site, to->second.entry);
          memcpy(arm + off, &insn, sizeof insn);
        }
      }
      c->publish(dest, arm, size, PROT_READ | PROT_EXEC);
      c->next_code += size;
      // A 64-byte step covers both 64 and 128 byte I-cache lines.
      r->x[1] = dest & ~63ULL;
      r->x[0] = (c->next_code - r->x[1] + 63) / 64;
      for (auto &op : ops)
        c->fault_pc.push_back({dest + op.HostEntryOffset, pc + op.GuestEntryOffset});
      if (auto in = c->incoming.find(pc); in != c->incoming.end())
        for (U site : in->second) c->patch(site, target);
      for (auto [rip, site] : it->second.exits) c->incoming[rip].push_back(site);
    };
    auto &slot = TranslationSlot::at(c->compat ? pc ^ 0x2000 : pc);
    const Translation *saved = slot.get();
    if (!decoding.writable && saved && saved->compat == c->compat && saved->pc == pc &&
        !memcmp(saved->input.data(), decoding.bytes + saved->low, saved->input.size())) {
      reused.add(start);
      auto arm = saved->arm; // private copy for branch patching
      publish(saved->end, saved->entry, arm.data(), arm.size(), saved->exits, saved->ops);
    } else {
      FEXCore::Allocator::InitializeThread();
      t->jit->CurrentFrame->State.rip = pc;
      t->jit->FrontendDecoder->ResetExecutableRangeCache();
      t->jit->FrontendDecoder->SetupDecodeInstructionsAtEntry(t->jit, pc, 0);
      // CompileCode appends to FEX's shared host buffer. Nothing executes
      // there or retains its pointers after we copy a block. Reuse it under
      // mm.lock instead of entering FEX's native cache and shadow stack reset.
      c->core()->GetLatest()->Reset();
      auto result = c->core()->CompileCode(t->jit, pc);
      compiles.add(start);
      t->jit->CPUBackend->ClearRelocations();
      auto &b = result.CompiledCode;
      auto entry = b.EntryPoints.find(pc);
      // FEX's staging code buffer itself fits within imm26 reach.
      if (!b.BlockBegin || entry == b.EntryPoints.end() || !result.DebugData || b.Size > arena) return 4;
      if (vm_stats && c->compiled.insert(pc).second) __atomic_fetch_add(&distinct, 1, __ATOMIC_RELAXED);
      U end = std::max(pc + 1, result.StartAddr + result.Length);
      U offset = entry->second - b.BlockBegin;
      if (!saved) slot.save(c->compat, pc, end, offset, b.BlockBegin, b.Size, *result.DebugData);
      publish(end, offset, b.BlockBegin, b.Size, result.DebugData->DirectExits, result.DebugData->GuestOpcodes);
    }
    decoding = {};
    if (c->draining) return 0;
  } else {
    hits.add(start);
  }
  // Keep short-lived tasks at one chunk. Changing the index mask
  // discards the old contents, so refill the requested RIP last.
  if (t->chunks == 1 && ++t->fills > chunk / sizeof(Link)) t->map_table(c->space, table_chunks);
  t->insert(pc, it->second.entry);
  return 0;
}

void fex_poll(fex_thread *t) { __atomic_store_n(t->poll(), 1, __ATOMIC_RELEASE); }

extern "C" U fex_fallback(U func, U a, U b, U c, void *vectors);
static int fallback(fex_thread *t, regs_t *r) {
  using namespace FEXCore::Core;
  U index = r->x[3];
  if (index >= OPINDEX_VPCMPESTRX || index == OPINDEX_F80CVTTOINT_2 || index == OPINDEX_F80CVTTOINT_4) return 4;
  auto frame = t->jit->CurrentFrame;
  U func = frame->Pointers.FallbackHandlerPointers[index].Func;
  if (!func) return 4;
  U a = r->x[0], b = r->x[1];
  if (index < OPINDEX_F64SIN) b = U(frame);
  else a = U(frame);
  memcpy(frame->State.flags, t->cpu().flags, sizeof frame->State.flags);
  r->x[0] = fex_fallback(func, a, b, r->x[2], r->q);
  memcpy(t->cpu().flags, frame->State.flags, sizeof frame->State.flags);
  return 0;
}

int fex_svc(fex_thread *t, int op, regs_t *r, U *addr) {
  auto &s = t->cpu();
  *addr = s.rip;
  switch (op) {
    case 0x501: {
      U start = start_time();
      resume(t, r);
      if (__atomic_exchange_n(t->poll(), 0, __ATOMIC_ACQ_REL)) {
        polls.add(start);
        return 0;
      }
      int sig = lookup(t, r);
      misses.add(start);
      return sig;
    }
    case 0x502:
      resume(t, r);
      return 0;
    case 0x503: {
      auto v = t->owner->ctx->RunCPUIDFunction(s.gregs[REG_RAX], s.gregs[REG_RCX]);
      s.gregs[REG_RAX] = v.eax;
      s.gregs[REG_RBX] = v.ebx;
      s.gregs[REG_RCX] = v.ecx;
      s.gregs[REG_RDX] = v.edx;
      s.rip += r->x[0];
      resume(t, r);
      return 0;
    }
    case 0x504: {
      auto &info = t->frame->SynchronousFaultData;
      *addr = info.FaultAddress;
      resume(t, r);
      return info.Signal > 0 && info.Signal <= 64 ? info.Signal : 4;
    }
    case 0x505: return fallback(t, r);
    case 0x506: {
      auto v = t->owner->ctx->RunXCRFunction(r->x[1]);
      r->x[0] = v.eax | U(v.edx) << 32;
      return 0;
    }
    case 0x507:
      arc4random_buf(&r->x[0], sizeof(U));
      r->x[1] = 1;
      return 0;
    case 0x508:
      fex_invalidate(t->owner, r->x[1], r->x[1] + 1);
      resume(t, r);
      return 0;
    default: return 4;
  }
}

U fex_call(fex_thread *t, U *args, U *sp) {
  auto &s = t->cpu();
  constexpr int regs[] = {REG_RDI, REG_RSI, REG_RDX, REG_R10, REG_R8, REG_R9};
  constexpr int regs32[] = {REG_RBX, REG_RCX, REG_RDX, REG_RSI, REG_RDI, REG_RBP};
  auto map = t->owner->compat ? regs32 : regs;
  U mask = t->owner->compat ? UINT32_MAX : UINT64_MAX;
  for (int i = 0; i < 6; i++) args[i] = s.gregs[map[i]] & mask;
  *sp = s.gregs[REG_RSP] & mask;
  t->number = s.gregs[REG_RAX] & mask;
  s.rip = (s.rip + 2) & mask;
  args[6] = s.rip;
  return t->number;
}
void fex_result(fex_thread *t, U value) { t->cpu().gregs[REG_RAX] = t->owner->compat ? uint32_t(value) : value; }
void fex_restart(fex_thread *t) {
  t->cpu().rip -= 2;
  fex_result(t, t->number);
}
int fex_arch_prctl(fex_thread *t, U op, U arg) {
  if (op < 0x1001 || op > 0x1004) return -22;
  auto &s = t->cpu();
  auto &base = (op == 0x1001 || op == 0x1004) ? s.gs_cached : s.fs_cached;
  if (op > 0x1002) return user_write(t->owner->space, arg, &base, 8);
  if (arg >= X86_LIMIT) return -1;
  base = arg;
  return 0;
}

// Three per-thread Linux TLS slots. Clone first snapshots the caller's
// descriptor, then installs it in the child before the child can run.
static constexpr uint32_t first_tls = 6, end_tls = first_tls + 3;
static bool clear_tls(const fex_tls &d) {
  return !d.base && !d.limit && (!d.flags || d.flags == 0x28);
}
int fex_read_tls(fex_thread *t, U addr, fex_tls *d, int allocate) {
  if (user_read(t->owner->space, addr, d, sizeof *d)) return -14;
  d->flags &= 0x7f;
  if (!clear_tls(*d) && (!(d->flags & 1) || (d->flags & 0x24))) return -22;
  if (d->entry == UINT32_MAX && allocate) {
    for (d->entry = first_tls; d->entry < end_tls; ++d->entry)
      if (!t->gdt[d->entry].P) return user_write(t->owner->space, addr, &d->entry, 4);
    return -3;
  }
  return d->entry >= first_tls && d->entry < end_tls ? 0 : -22;
}
void fex_set_tls(fex_thread *t, const fex_tls *d) {
  auto &g = t->gdt[d->entry];
  g = {};
  if (!clear_tls(*d)) {
    CPU::SetGDTBase(&g, d->base);
    CPU::SetGDTLimit(&g, d->limit);
    g.D = g.P = g.S = 1;
    g.DPL = 3;
    g.Type = 1 | ((d->flags & 2) << 1) | ((d->flags & 8) ? 0 : 2);
    g.G = !!(d->flags & 16);
    g.AVL = !!(d->flags & 64);
  }
  auto &s = t->cpu();
  if ((s.gs_idx >> 3) == d->entry) s.gs_cached = d->base;
  if ((s.fs_idx >> 3) == d->entry) s.fs_cached = d->base;
}
int fex_thread_area(fex_thread *t, U addr, int set) {
  fex_tls d{};
  if (set) {
    int r = fex_read_tls(t, addr, &d, 1);
    if (!r) fex_set_tls(t, &d);
    return r;
  }
  auto m = t->owner->space;
  if (user_read(m, addr, &d.entry, 4)) return -14;
  if (d.entry < first_tls || d.entry >= end_tls) return -22;
  auto g = t->gdt[d.entry];
  d.base = CPU::CalculateGDTBase(g);
  d.limit = CPU::CalculateGDTLimit(g);
  d.flags = g.D | ((g.Type & 4) >> 1) | ((g.Type & 2) ? 0 : 8) | (g.G << 4) | (!g.P << 5) | (g.AVL << 6);
  return user_write(m, addr, &d, sizeof d);
}
namespace Frame64 {  // the kernel's x86-64 layouts
  constexpr size_t UC_MCONTEXT = 40, UC_SIGMASK = 296, UC_SIZE = 304;
  constexpr size_t FRAME_SIZE = 8 + UC_SIZE + 128;  // pretcode, ucontext, siginfo
  // sigcontext's registers in order (r8..r15, rdi, rsi, rbp, rbx, rdx, rax, rcx, rsp), FEX's numbering of
  // them (an instruction's: rax, rcx, rdx, rbx, rsp, rbp, rsi, rdi)
  using namespace FEXCore::X86State;
  constexpr int ORDER[] = {8, 9, 10, 11, 12, 13, 14, 15, REG_RDI, REG_RSI, REG_RBP, REG_RBX, REG_RDX, REG_RAX, REG_RCX, REG_RSP};
} // namespace Frame64

// FEX indexes the physical x87 register file. FXSAVE stores it in stack
// order, but the tag bits still identify physical registers.
static uint16_t x87_status(const CPU &s) {
  uint16_t sw = (s.flags[X87FLAG_TOP_LOC] & 7) << 11;
  for (unsigned i = 0; i < 16; ++i)
    if (i < 11 || i > 13) sw |= (s.flags[X87FLAG_BASE + i] & 1) << i;
  return sw;
}
static void set_x87_status(CPU &s, uint16_t sw) {
  s.flags[X87FLAG_TOP_LOC] = (sw >> 11) & 7;
  for (unsigned i = 0; i < 16; ++i)
    if (i < 11 || i > 13) s.flags[X87FLAG_BASE + i] = (sw >> i) & 1;
}
void fxsave(FEXCore::Core::CPUState& S, uint8_t* fx) {
  memset(fx, 0, 512);
  memcpy(fx, &S.FCW, 2);
  uint16_t sw = x87_status(S);
  memcpy(fx + 2, &sw, 2);
  fx[4] = S.AbridgedFTW;
  memcpy(fx + 8, &S.FIP, 8);
  memcpy(fx + 24, &S.mxcsr, 4);
  uint32_t mask = 0xffff;
  memcpy(fx + 28, &mask, 4);
  for (int i = 0; i < 8; i++) memcpy(fx + 32 + 16 * i, S.mm[(S.flags[X87FLAG_TOP_LOC] + i) & 7], 16);
  for (int i = 0; i < 16; i++) memcpy(fx + 160 + 16 * i, S.xmm.sse.data[i], 16);
}
void fxrstor(FEXCore::Core::CPUState& S, const uint8_t* fx) {
  memcpy(&S.FCW, fx, 2);
  uint16_t sw;
  memcpy(&sw, fx + 2, 2);
  set_x87_status(S, sw);
  S.AbridgedFTW = fx[4];
  memcpy(&S.FIP, fx + 8, 8);
  memcpy(&S.mxcsr, fx + 24, 4);
  for (int i = 0; i < 8; i++) memcpy(S.mm[(S.flags[X87FLAG_TOP_LOC] + i) & 7], fx + 32 + 16 * i, 16);
  for (int i = 0; i < 16; i++) memcpy(S.xmm.sse.data[i], fx + 160 + 16 * i, 16);
}

// the YMM registers' upper halves too, as Linux's frame has them (XSAVE's layout: x87 and SSE, the header,
// then YMM_Hi128; the magic numbers that say it is there): FEX's AVX, which a handler's own AVX code (glibc's
// memcpy, its vzeroupper) would otherwise change under the code it interrupted, an AVX memmove's vectors
// halfway through. FEX keeps them in avx_high (Arm without SVE256, all dockless runs on)
namespace XState {
  constexpr uint32_t MAGIC1 = 0x46505853, MAGIC2 = 0x46505845;  // FP_XSTATE_MAGIC1, 2
  constexpr size_t SW = 464, HDR = 512, YMMH = 576, SIZE = YMMH + 256, TOTAL = SIZE + 4;
  constexpr uint64_t FEATURES = 7;  // x87, SSE, YMM
} // namespace XState
void xsave(FEXCore::Core::CPUState& S, uint8_t* fx) {
  using namespace XState;
  fxsave(S, fx);
  uint32_t sw[12] = {MAGIC1, (uint32_t)TOTAL, (uint32_t)FEATURES, 0, (uint32_t)SIZE};  // magic1, extended_size, xfeatures (64-bit), xstate_size
  memcpy(fx + SW, sw, sizeof sw);
  memset(fx + HDR, 0, 64);
  memcpy(fx + HDR, &FEATURES, 8);  // xstate_bv
  for (int i = 0; i < 16; i++) memcpy(fx + YMMH + 16 * i, S.avx_high[i], 16);
  memcpy(fx + SIZE, &MAGIC2, 4);
}
void xrstor(FEXCore::Core::CPUState& S, const uint8_t* fx) {
  using namespace XState;
  fxrstor(S, fx);
  uint32_t m1, size, m2;
  memcpy(&m1, fx + SW, 4);
  memcpy(&size, fx + SW + 4, 4);
  if (m1 != MAGIC1 || size < TOTAL) return;  // (a frame of x87 and SSE alone: the upper halves left as they are)
  memcpy(&m2, fx + SIZE, 4);
  if (m2 != MAGIC2) return;
  uint64_t bv;
  memcpy(&bv, fx + HDR, 8);
  for (int i = 0; i < 16; i++) {
    if (bv & 4) memcpy(S.avx_high[i], fx + YMMH + 16 * i, 16);
    else memset(S.avx_high[i], 0, 16);  // (YMM's state not in it: its initial one, zeros)
  }
}

static U flags_of(fex_thread *t) {
  auto &h = t->jit->CurrentFrame->State;
  auto &s = t->cpu();
  memcpy(h.flags, s.flags, sizeof s.flags);
  h.pf_raw = s.pf_raw;
  h.af_raw = s.af_raw;
  return t->owner->ctx->ReconstructCompactedEFLAGS(t->jit, false, nullptr, 0);
}

static void set_flags(fex_thread *t, U flags) {
  auto &h = t->jit->CurrentFrame->State;
  auto &s = t->cpu();
  memcpy(h.flags, s.flags, sizeof s.flags);
  t->owner->ctx->SetFlagsFromCompactedEFLAGS(t->jit, flags);
  memcpy(s.flags, h.flags, sizeof s.flags);
  s.pf_raw = h.pf_raw;
  s.af_raw = h.af_raw;
}

void fex_spill(fex_thread *t, regs_t *r) {
  auto &s = t->cpu();
  auto &c = t->owner->signals.GetConfig();
  auto &pc = t->owner->fault_pc;
  auto it = std::upper_bound(pc.begin(), pc.end(), r->pc, [](U key, FaultPC op) { return key < op.arm; });
  if (it != pc.begin() && r->pc < t->owner->next_code) s.rip = std::prev(it)->rip;
  for (int i = 0; i < c.SRAGPRCount; i++) s.gregs[i] = r->x[c.SRAGPRMapping[i]];
  for (int i = 0; i < c.SRAFPRCount; i++) memcpy(s.xmm.sse.data[i], r->q[c.SRAFPRMapping[i]], 16);
  memcpy(s.flags + RFLAG_NZCV_LOC, &r->pstate, 4);
  s.pf_raw = r->x[26];
  s.af_raw = r->x[27];
  resume(t, r);
}

namespace Frame32 {
using Word = uint32_t;
struct Machine {
  Word gs, fs, es, ds, regs[8], trap, error, ip, cs, flags, sp, ss, fp, mask, cr2;
};
struct User {
  Word flags, link, stack, status, size;
  Machine mc;
  Word mask[2];
};
struct Legacy {
  Word ret, sig;
  Machine mc;
  uint8_t unused[624];  // sizeof(_fpstate_32), retained for extramask's offset
  Word high;
  uint8_t code[8];
};
struct Realtime {
  Word ret, sig, pinfo, puc;
  Word info[32];
  User uc;
  uint8_t code[8];
};
static_assert(sizeof(Machine) == 88 && sizeof(Legacy) == 732 && sizeof(Realtime) == 268);
constexpr int order[] = {REG_RDI, REG_RSI, REG_RBP, REG_RSP, REG_RBX, REG_RDX, REG_RCX, REG_RAX};
// On i386 the 64-byte-aligned XSAVE area is preceded by the i387 environment.
constexpr size_t prefix = 112;
constexpr Word fp_size = prefix + XState::TOTAL;
static int deliver(fex_thread *t, int sig, U handler, U flags, U restorer, U mask, U alt, U size, const void *info) {
  auto &s = t->cpu();
  auto m = t->owner->space;
  bool rt = flags & 4;  // SA_SIGINFO
  U rsp = uint32_t(s.gregs[REG_RSP]);
  bool on_alt = size && rsp > alt && rsp - alt <= size;
  U top = (flags & 0x08000000) && size && !on_alt ? alt + size : rsp;
  size_t bytes = rt ? sizeof(Realtime) : sizeof(Legacy);
  U fp = ((top - XState::TOTAL) & ~63ULL) - prefix;
  U sp = ((fp - bytes + 4) & ~15ULL) - 4;
  if (top > I386_LIMIT || sp >= top || (on_alt && sp < alt)) return -1;
  Word env[fp_size / 4]{};
  auto fx = reinterpret_cast<uint8_t *>(env) + prefix;
  xsave(s, fx);
  memcpy(fx + XState::SW + 4, &fp_size, 4);
  env[0] = 0xffff0000 | s.FCW;
  env[1] = 0xffff0000 | x87_status(s);
  env[2] = 0xffff0000;
  env[3] = s.FIP;
  env[4] = s.cs_idx;
  env[6] = 0xffff0000 | s.ds_idx;
  env[27] = env[1] & 0xffff;  // status and FXSR magic
  for (unsigned i = 0; i < 8; ++i) {
    unsigned exponent = s.mm[i][1] & 0x7fff;
    U significand = s.mm[i][0];
    unsigned tag = 3;  // empty
    if (s.AbridgedFTW & (1 << i)) {
      if (!exponent && !significand) tag = 1;  // zero
      else tag = exponent && exponent != 0x7fff && (significand >> 63) ? 0 : 2;
    }
    env[2] |= tag << (i * 2);
    memcpy(reinterpret_cast<uint8_t *>(env) + 28 + 10 * i, fx + 32 + 16 * i, 10);
  }
  Machine mc{};
  mc.gs = s.gs_idx; mc.fs = s.fs_idx; mc.es = s.es_idx; mc.ds = s.ds_idx;
  for (int i = 0; i < 8; ++i) mc.regs[i] = s.gregs[order[i]];
  mc.ip = s.rip; mc.cs = s.cs_idx; mc.flags = flags_of(t); mc.sp = rsp; mc.ss = s.ss_idx;
  mc.fp = fp; mc.mask = mask;
  if (sig == 11) memcpy(&mc.cr2, static_cast<const uint8_t *>(info) + 16, 4);
  if (user_write(m, fp, env, sizeof env)) return -1;
  Word pinfo = 0, puc = 0;
  if (rt) {
    Realtime f{};
    f.ret = restorer; f.sig = sig;
    f.pinfo = pinfo = sp + offsetof(Realtime, info);
    f.puc = puc = sp + offsetof(Realtime, uc);
    auto src = static_cast<const uint8_t *>(info);
    memcpy(f.info, src, 12);
    memcpy(f.info + 3, src + 16, 112);
    if (sig == 31 && f.info[2] == 1) memcpy(f.info + 4, src + 24, 8);  // SIGSYS
    f.uc.flags = 1;
    f.uc.stack = alt; f.uc.status = size ? on_alt : 2; f.uc.size = size;
    f.uc.mc = mc;
    memcpy(f.uc.mask, &mask, 8);
    memcpy(f.code, "\xb8\xad\0\0\0\xcd\x80", 8);
    if (user_write(m, sp, &f, sizeof f)) return -1;
  } else {
    Legacy f{};
    f.ret = restorer; f.sig = sig; f.mc = mc; f.high = mask >> 32;
    memcpy(f.code, "\x58\xb8\x77\0\0\0\xcd\x80", 8);
    if (user_write(m, sp, &f, sizeof f)) return -1;
  }
  s.gregs[REG_RSP] = sp;
  s.gregs[REG_RAX] = sig;
  s.gregs[REG_RDX] = pinfo;
  s.gregs[REG_RCX] = puc;
  s.rip = handler;
  set_flags(t, mc.flags & ~0x700U);
  return 0;
}

static int restore(fex_thread *t, U *mask, U *alt, U *size) {
  auto &s = t->cpu();
  auto m = t->owner->space;
  U sp = uint32_t(s.gregs[REG_RSP]);
  Machine mc;
  if (t->number == 173) {
    User uc;
    if (sp < 4 || user_read(m, sp - 4 + offsetof(Realtime, uc), &uc, sizeof uc)) return -1;
    mc = uc.mc;
    memcpy(mask, uc.mask, 8);
    *alt = uc.stack;
    *size = uc.status & 2 ? 0 : uc.size;
  } else {
    Word high;
    if (sp < 8 || user_read(m, sp, &mc, sizeof mc) || user_read(m, sp - 8 + offsetof(Legacy, high), &high, 4)) return -1;
    *mask = mc.mask | (U(high) << 32);
  }
  if (mc.fp) {
    uint8_t buf[fp_size]{};
    auto fx = buf + prefix;
    if (user_read(m, mc.fp, buf, prefix + 512)) return -1;
    Word magic;
    memcpy(&magic, fx + XState::SW, 4);
    if (magic == XState::MAGIC1 && user_read(m, U(mc.fp) + prefix + 512, fx + 512, XState::TOTAL - 512)) return -1;
    // The handler can edit the i387 fields in the legacy prefix.
    memcpy(fx, buf, 2);
    memcpy(fx + 2, buf + 4, 2);
    memcpy(fx + 8, buf + 12, 4);
    memset(fx + 12, 0, 4);
    uint16_t tags;
    memcpy(&tags, buf + 8, 2);
    fx[4] = 0;
    for (int i = 0; i < 8; ++i) {
      if (((tags >> (2 * i)) & 3) != 3) fx[4] |= 1 << i;
      memcpy(fx + 32 + 16 * i, buf + 28 + 10 * i, 10);
    }
    xrstor(s, fx);
  }
  for (int i = 0; i < 8; ++i) s.gregs[order[i]] = mc.regs[i];
  s.gs_idx = mc.gs; s.fs_idx = mc.fs; s.es_idx = mc.es; s.ds_idx = mc.ds;
  auto base = [&](uint16_t selector) {
    unsigned i = selector >> 3;
    return !(selector & 4) && i >= first_tls && i < end_tls ? CPU::CalculateGDTBase(t->gdt[i]) : 0U;
  };
  s.gs_cached = base(s.gs_idx); s.fs_cached = base(s.fs_idx);
  s.es_cached = base(s.es_idx); s.ds_cached = base(s.ds_idx);
  s.rip = mc.ip;
  set_flags(t, mc.flags);
  return 0;
}
} // namespace Frame32

int fex_signal(fex_thread *t, int sig, U handler, U flags, U restorer, U mask, U alt, U size, const void *info) {
  if (t->owner->compat) return Frame32::deliver(t, sig, handler, flags, restorer, mask, alt, size, info);
  using namespace Frame64;
  auto &s = t->cpu();
  auto m = t->owner->space;
  U rsp = s.gregs[REG_RSP];
  bool on_alt = size && rsp > alt && rsp - alt <= size;
  U top = ((flags & 0x08000000) && size && !on_alt) ? alt + size : rsp - 128;
  U fx = (top - XState::TOTAL) & ~63ULL, sp = ((fx - FRAME_SIZE) & ~15ULL) - 8;
  U frame[FRAME_SIZE / 8]{};
  uint8_t fp[XState::TOTAL];
  xsave(s, fp);
  frame[0] = restorer;
  auto uc = frame + 1;
  uc[0] = 1;
  uc[2] = alt;
  uc[3] = size ? on_alt : 2;
  uc[4] = size;
  uc[UC_SIGMASK / 8] = mask;
  auto mc = uc + UC_MCONTEXT / 8;
  for (int i = 0; i < 16; i++) mc[i] = s.gregs[ORDER[i]];
  mc[16] = s.rip;
  mc[17] = flags_of(t);
  mc[18] = 0x002b000000000033ULL;
  mc[23] = fx;
  memcpy(uc + UC_SIZE / 8, info, 128);
  if (top >= X86_LIMIT || sp >= top || user_write(m, fx, fp, sizeof fp) || user_write(m, sp, frame, sizeof frame)) return -1;
  s.gregs[REG_RSP] = sp;
  s.gregs[REG_RDI] = sig;
  s.gregs[REG_RSI] = sp + 8 + UC_SIZE;
  s.gregs[REG_RDX] = sp + 8;
  s.gregs[REG_RAX] = 0;
  s.rip = handler;
  set_flags(t, mc[17] & ~0x700ULL);
  return 0;
}

int fex_sigreturn(fex_thread *t, U *mask, U *alt, U *size) {
  if (t->owner->compat) return Frame32::restore(t, mask, alt, size);
  using namespace Frame64;
  auto &s = t->cpu();
  auto m = t->owner->space;
  U uc[UC_SIZE / 8];
  if (user_read(m, s.gregs[REG_RSP], uc, sizeof uc)) return -1;
  auto mc = uc + UC_MCONTEXT / 8;
  if (mc[23]) {
    uint8_t fp[XState::TOTAL]{};
    if (user_read(m, mc[23], fp, 512)) return -1;
    uint32_t magic;
    memcpy(&magic, fp + XState::SW, 4);
    if (magic == XState::MAGIC1 && user_read(m, mc[23] + 512, fp + 512, sizeof fp - 512)) return -1;
    xrstor(s, fp);
  }
  for (int i = 0; i < 16; i++) s.gregs[ORDER[i]] = mc[i];
  s.rip = mc[16];
  set_flags(t, mc[17]);
  *mask = uc[UC_SIGMASK / 8];
  *alt = uc[2];
  *size = (uc[3] & 2) ? 0 : uc[4];
  return 0;
}

U fex_site(fex_context *c, U from, U to) {
  auto it = c->blocks.find(from);
  if (it != c->blocks.end())
    for (auto [rip, site] : it->second.exits) if (rip == to) return site;
  return 0;
}

U fex_target(fex_thread *t, U pc) {
  for (auto link : t->bucket(pc).ways)
    if (link.rip == pc && link.target) return link.target;
  return 0;
}
