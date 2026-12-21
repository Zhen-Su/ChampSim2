#ifndef CHAMPSIM_AARCH64_EXECUTION_H
#define CHAMPSIM_AARCH64_EXECUTION_H

#include <array>
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <vector>

#include "runtime_config.h"

namespace champsim::aarch64
{
// Per-core timing for A64 instructions with a recorded opcode. The core
// still enforces its global execute width and register dependencies.
class execution_model
{
  struct unit {
    unsigned latency;
    unsigned initiation_interval;
    std::vector<uint64_t> ready;
    std::size_t next_port = 0;

    bool issue(uint64_t cycle, unsigned cost)
    {
      // Issue calls are in cycle order. Equal intervals within a unit keep
      // this circular queue ordered by availability. Check the last required
      // port before reserving any, so a rejected pair uses no resources.
      if (ready.at((next_port + cost - 1) % ready.size()) > cycle)
        return false;
      for (unsigned i = 0; i < cost; ++i) {
        ready.at(next_port) = cycle + initiation_interval;
        next_port = (next_port + 1) % ready.size();
      }
      return true;
    }
  };

  enum kind : std::size_t { integer, multiply, divide, fp, simd, agu, count };
  std::array<unit, count> units{};
  bool active = false;
  unsigned pair_agu_cost = 2;

  // Broad A64 encoding groups, not a second architectural decoder. A
  // captured memory access takes priority even for a SIMD register.
  static kind classify(uint32_t opcode, bool has_memory)
  {
    if (has_memory)
      return agu;
    if ((opcode & 0x7f000000u) == 0x1b000000u) // integer three-source multiply family
      return multiply;
    if ((opcode & 0x7fe0f800u) == 0x1ac00800u) // UDIV / SDIV, W and X
      return divide;
    if ((opcode & 0x7e000000u) == 0x1e000000u) // scalar FP, including fused operations
      return fp;
    if ((opcode & 0x0e000000u) == 0x0e000000u) // remaining Advanced SIMD / FP group
      return simd;
    return integer;
  }

public:
  void configure(const champsim::runtime_config& cfg, const std::string& cpu_prefix)
  {
    const auto base = cpu_prefix + ".aarch64.";
    const auto make_unit = [&](const char* name, unsigned latency, unsigned interval, uint16_t ports) {
      const auto key = base + name + ".";
      return unit{cfg.positive_value<unsigned>(key + "latency", latency), cfg.positive_value<unsigned>(key + "initiation_interval", interval),
                  std::vector<uint64_t>(cfg.positive_value<uint16_t>(key + "ports", ports))};
    };

    // Consult all knobs even in a default run so --knobs can enumerate them.
    active = cfg.value<bool>(base + "enabled", false);
    pair_agu_cost = cfg.positive_value<unsigned>(base + "pair_agu_cost", 2);
    units[integer] = make_unit("integer", 1, 1, 3);
    units[multiply] = make_unit("multiply", 3, 1, 1);
    units[divide] = make_unit("divide", 12, 12, 1);
    units[fp] = make_unit("fp", 4, 1, 2);
    units[simd] = make_unit("simd", 3, 1, 2);
    units[agu] = make_unit("agu", 1, 1, 2);
    if (pair_agu_cost > 2 || pair_agu_cost > units[agu].ready.size())
      throw std::runtime_error("runtime config: " + base + "pair_agu_cost must be 1 or 2 and cannot exceed " + base + "agu.ports");
  }

  [[nodiscard]] bool enabled() const { return active; }

  [[nodiscard]] unsigned latency(uint32_t opcode, bool has_memory) const { return active ? units[classify(opcode, has_memory)].latency : 0; }

  [[nodiscard]] bool issue(uint32_t opcode, uint64_t cycle, bool has_memory)
  {
    if (!active)
      return true;
    // Load/store register pair, including FP/SIMD pairs and non-temporal forms.
    const bool pair = has_memory && (opcode & 0x3a000000u) == 0x28000000u;
    return units[classify(opcode, has_memory)].issue(cycle, pair ? pair_agu_cost : 1);
  }
};
} // namespace champsim::aarch64

#endif
