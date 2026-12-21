#ifndef CHAMPSIM_AARCH64_TRACE_H
#define CHAMPSIM_AARCH64_TRACE_H

#include <algorithm>
#include <array>
#include <cstdint>
#include <vector>

#include "address.h"
#include "champsim.h"
#include "trace_instruction.h"

namespace champsim::aarch64
{
struct access {
  champsim::address va, pa;
  uint8_t width;
  bool physical, io;
};

// Fragments are in operand order within each direction, with all reads
// before writes. Never extrapolate a captured PA across a page boundary.
struct memory {
  std::vector<access> fragments{};
  std::size_t loads = 0;

  void append(uint64_t va, uint64_t pa, unsigned size, bool physical, bool io)
  {
    unsigned remaining = std::max(1u, size);
    while (remaining != 0) {
      const auto to_line = BLOCK_SIZE - static_cast<unsigned>(va % BLOCK_SIZE);
      const auto to_page = PAGE_SIZE - static_cast<unsigned>(va % PAGE_SIZE);
      const auto bytes = std::min({remaining, to_line, to_page});
      fragments.push_back({champsim::address{va}, champsim::address{pa}, static_cast<uint8_t>(bytes), physical && !io, io});
      if (bytes == to_page)
        physical = false;
      remaining -= bytes;
      va += bytes;
      pa += bytes;
    }
  }

  // Some QEMU backends emit one combined access, others emit one per
  // register. Split a combined, aligned pair only once.
  void split_pair(uint32_t opcode)
  {
    if (fragments.size() != 1 || (opcode & 0x3a000000u) != 0x28000000u)
      return;
    const auto bytes = (opcode & (1u << 26)) ? 4u << (opcode >> 30) : 4u << (opcode >> 31);
    const auto first = fragments.front();
    if (first.width != 2 * bytes || first.io)
      return;
    fragments.front().width = static_cast<uint8_t>(bytes);
    fragments.push_back({first.va + bytes, first.pa + bytes, static_cast<uint8_t>(bytes), first.physical, false});
    if (loads != 0)
      ++loads;
  }
};

inline bool writes_base(uint32_t opcode)
{
  const bool pair = (opcode & 0x3a800000u) == 0x28800000u; // pair pre/post-index
  const bool single = (opcode & 0x3b200400u) == 0x38000400u; // single pre/post-index
  const bool structure = (opcode & 0xbe800000u) == 0x0c800000u; // NEON post-index
  return pair || single || structure;
}

inline uint64_t little_endian(const unsigned char* ptr, unsigned length)
{
  uint64_t result = 0;
  for (unsigned i = 0; i < length; ++i)
    result |= static_cast<uint64_t>(ptr[i]) << (8 * i);
  return result;
}

struct metadata {
  const input_instr_v2& record;
  const unsigned char* bytes;
  unsigned features;
  explicit metadata(const input_instr_v2& raw)
      : record(raw), bytes(raw.source_memory_value[0] + TRACE_AARCH64_METADATA_OFFSET), features(raw.reserved[TRACE_RESERVED_FEATURES])
  {
  }

  [[nodiscard]] bool present() const { return (features & TRACE_FEATURE_AARCH64_METADATA) != 0; }
  [[nodiscard]] uint32_t opcode() const { return present() ? static_cast<uint32_t>(little_endian(bytes, 4)) : 0; }

  // The first six slots retain their v2 offsets. A zero VA with a nonzero
  // width is a real access in the tagged format, including bare-metal code.
  template <typename Addresses, typename Widths, typename Physical>
  void collect(memory& mem, std::vector<champsim::address>& operands, const Addresses& vas, const Widths& widths, const Physical& pas,
               bool write) const
  {
    for (std::size_t slot = 0; slot < std::size(vas); ++slot) {
      if (vas[slot] == 0 && !(present() && widths[slot] != 0))
        continue;
      const bool valid = present() ? (bytes[4 + write] & (1u << slot)) != 0 : pas[slot] != 0;
      const bool io = present() && (bytes[6 + write] & (1u << slot)) != 0;
      operands.emplace_back(vas[slot]);
      mem.append(vas[slot], pas[slot], widths[slot], valid, io);
    }
    if (present() && (features & TRACE_FEATURE_EXTRA_MEMORY) != 0) {
      for (unsigned i = 0; i < 5; ++i) {
        const auto* extra = record.source_memory_value[i / 2] + TRACE_AARCH64_METADATA_OFFSET + 12 + 18 * (i % 2);
        const auto size = extra[16], flags = extra[17];
        if (!size || ((flags & 1) != 0) != write)
          continue;
        const auto va = little_endian(extra, 8);
        operands.emplace_back(va);
        mem.append(va, little_endian(extra + 8, 8), size, (flags & 2) != 0, (flags & 4) != 0);
      }
    }
  }
};
} // namespace champsim::aarch64
#endif
