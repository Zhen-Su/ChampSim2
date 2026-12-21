#ifndef CHAMPSIM_AARCH64_ORDER_H
#define CHAMPSIM_AARCH64_ORDER_H

#include <algorithm>
#include <cstdint>
#include <vector>

#include "aarch64_trace.h"

namespace champsim::aarch64
{
// Replay the memory effects recorded by QEMU. The trace fixes whether an
// exclusive store succeeded. No new memory values or retry paths are created.
enum class ordering : uint8_t { normal, acquire, release, fence, sync, instruction, exclusive_load, exclusive_store, atomic, clear };

constexpr ordering decode_order(uint32_t word)
{
  switch (word & 0xfffff0ffu) {
  case 0xd50330bfu: return ordering::fence;       // DMB
  case 0xd503309fu: return ordering::sync;        // DSB
  case 0xd50330dfu: return ordering::instruction; // ISB
  case 0xd503305fu: return ordering::clear;       // CLREX
  }
  if ((word & 0x3ffffc00u) == 0x38bfc000u) // LDAPR
    return ordering::acquire;
  if ((word & 0x3f200c00u) == 0x19000000u) // LDAPUR / STLUR
    return (word & 0x00c00000u) ? ordering::acquire : ordering::release;
  if (((word & 0x3f200c00u) == 0x38200000u && ((word >> 12) & 15) <= 8) || // LDADD, SWP and related LSE operations
      (word & 0x3fa07c00u) == 0x08a07c00u || (word & 0xbfa07c00u) == 0x08207c00u) // CAS and CASP
    return ordering::atomic;
  if ((word & 0x3f000000u) == 0x08000000u) {
    const bool load = (word & (1u << 22)) != 0;
    if ((word & (1u << 23)) != 0)
      return load ? ordering::acquire : ordering::release;
    return load ? ordering::exclusive_load : ordering::exclusive_store;
  }
  return ordering::normal;
}

constexpr bool atomic_write(ordering op) { return op == ordering::atomic || op == ordering::exclusive_store; }

// Conservative ordering at the issue boundary. Stores drain when admitted
// to the cache queue. Barrier domains are intentionally collapsed. Exclusive
// operations use stronger ordering than their relaxed encodings require.
struct issue_window {
  bool older_instruction = false;
  bool older_memory = false;
  bool hold_memory = false;
  bool hold_all = false;

  bool admit(ordering op, bool memory_op, bool completed, bool pending_store)
  {
    if (completed)
      return false;
    const bool serial = op == ordering::sync || op == ordering::instruction;
    const bool fence = op == ordering::fence || serial || op == ordering::clear || atomic_write(op);
    const bool wait = hold_all || (hold_memory && (memory_op || op != ordering::normal)) ||
                      ((fence || op == ordering::release) && (older_memory || pending_store)) ||
                      (op == ordering::instruction && older_instruction);
    older_instruction = true;
    older_memory |= memory_op;
    hold_memory |= fence || op == ordering::acquire || op == ordering::exclusive_load;
    hold_all |= serial;
    return !wait;
  }
};

// One reservation per in-flight atomic store, from execution to acceptance
// of its last store fragment. Shared by cores of one simulation only.
class atomic_lines
{
  struct reservation {
    uint32_t cpu;
    uint64_t id;
    champsim::block_number line;
  };
  std::vector<reservation> held{};

public:
  [[nodiscard]] bool conflicts(uint32_t cpu, const memory& mem) const
  {
    return std::any_of(held.begin(), held.end(), [&](const auto& owner) {
      return owner.cpu != cpu && std::any_of(mem.fragments.begin(), mem.fragments.end(), [&](const auto& fragment) {
        return fragment.physical && owner.line == champsim::block_number{fragment.pa};
      });
    });
  }

  void reserve(uint32_t cpu, uint64_t id, const memory& mem)
  {
    for (auto i = mem.loads; i < mem.fragments.size(); ++i) {
      if (mem.fragments[i].physical)
        held.push_back({cpu, id, champsim::block_number{mem.fragments[i].pa}});
    }
  }

  void release(uint32_t cpu, uint64_t id)
  {
    held.erase(std::remove_if(held.begin(), held.end(), [=](const auto& owner) { return owner.cpu == cpu && owner.id == id; }), held.end());
  }
};
} // namespace champsim::aarch64
#endif
