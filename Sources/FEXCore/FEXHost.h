// Private to the C++ bridge. The engine sees only the opaque types in fex_host.h.
#pragma once
#include "SwiftPM.h"
#include "fex_host.h"
#include <FEXCore/Debug/InternalThreadState.h>

using U = uint64_t;
using Context = FEXCore::Context::Context;
using Thread = FEXCore::Core::InternalThreadState;
using CPU = FEXCore::Core::CPUState;
using Frame = FEXCore::Core::CpuStateFrame;

void tell_cpuinfo(Context *ctx);

struct CacheSet;
constexpr U table_chunks = 256;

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

  mm *space() const;
  bool compat() const;
  Context *context() const;
  void restore_segment_bases();

  void map_table(mm *space, size_t n);
  CacheSet &bucket(U pc);
  void insert(U pc, U entry);
  void clear();
};
