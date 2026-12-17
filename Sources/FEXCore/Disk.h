// Translations kept across separate engine processes, one directory per image (docs/x86.md).
#pragma once
#include "FEXHost.h"
#include "Interface/Core/JIT/DebugData.h"
#include <span>

namespace disk {
using Exit = FEXCore::Core::DebugData::DirectExit;
using Op = FEXCore::Core::DebugDataGuestOpcode;

// An unlinked translation of the bytes [low, low + input.size()) of one
// non-writable executable page, compiled at pc in one x86 mode.
struct Entry {
  U pc, end, entry, low;
  bool compat;
  std::span<const uint8_t> input, arm;
  std::span<const Exit> exits;
  std::span<const Op> ops;
};

enum Mode { off, on, verify };
Mode mode();
// Map the segments written under the same build and CPU key. Once, from fex_create.
void open(const uint8_t key[16]);
// An entry for pc whose bytes match page (the page's host alias) exactly.
bool find(bool compat, U pc, const uint8_t *page, Entry &out);
// Queue a new entry, written as a new segment at exit or once enough accumulate.
void save(const Entry &e);
void stats();
}  // namespace disk
