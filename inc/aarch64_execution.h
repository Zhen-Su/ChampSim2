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

  enum kind : std::size_t {
    integer,
    multiply,
    divide,
    agu,
    fp,
    simd,
    fp_multiply,
    fp_divide,
    fp_sqrt,
    fp_fma,
    simd_fp_add,
    simd_fp_multiply,
    simd_divide,
    simd_sqrt,
    simd_fma,
    count
  };

  std::array<unit, count> units{};
  bool active = false;
  bool overlap_load = false;
  unsigned forward_latency = 0;
  unsigned logical_shifted_latency = 1;
  unsigned pair_agu_cost = 2;
  uint16_t fp_simd_ports = 0;
  uint16_t fp_simd_issued = 0;
  uint64_t fp_simd_cycle = 0;

  static constexpr kind parent(kind group) { return group <= simd ? group : (group <= fp_fma ? fp : simd); }

  static kind classify_vector(uint32_t opcode)
  {
    // Advanced SIMD three-same vector forms. FP16 has distinct encodings.
    // FADD/FSUB and FMLA/FMLS differ in bit 23. Leave that bit in the
    // FMUL and FDIV comparisons to exclude unrelated encodings.
    if ((opcode & 0xbf20fc00u) == 0x0e20d400u || (opcode & 0xbf60fc00u) == 0x0e401400u)
      return simd_fp_add;
    if ((opcode & 0xbfa0fc00u) == 0x2e20dc00u || (opcode & 0xbfe0fc00u) == 0x2e401c00u)
      return simd_fp_multiply;
    if ((opcode & 0xbfa0fc00u) == 0x2e20fc00u || (opcode & 0xbfe0fc00u) == 0x2e403c00u)
      return simd_divide;
    if ((opcode & 0xbfbffc00u) == 0x2ea1f800u || (opcode & 0xbffffc00u) == 0x2ef9f800u)
      return simd_sqrt;
    if ((opcode & 0xbf20fc00u) == 0x0e20cc00u || (opcode & 0xbf60fc00u) == 0x0e400c00u)
      return simd_fma;

    // Advanced SIMD by indexed element, including scalar destinations.
    // Size 01 here belongs to integer forms.
    if ((opcode & 0x00c00000u) != 0x00400000u) {
      if ((opcode & 0xaf00f400u) == 0x0f009000u)
        return simd_fp_multiply;
      if ((opcode & 0xaf00b400u) == 0x0f001000u)
        return simd_fma;
    }
    return simd;
  }

  // Broad A64 encoding groups, not a second architectural decoder. A
  // captured memory access takes priority even for a SIMD register.
  static kind classify(uint32_t opcode, bool has_memory)
  {
    if (has_memory)
      return agu;
    if ((opcode & 0x1e000000u) == 0x04000000u) // scalable vector and predicate operations
      return simd;
    if ((opcode & 0x7f000000u) == 0x1b000000u) // integer three-source multiply family
      return multiply;
    if ((opcode & 0x7fe0f800u) == 0x1ac00800u) // UDIV / SDIV, W and X
      return divide;
    if ((opcode & 0x7e000000u) == 0x1e000000u) {
      if ((opcode & 0xff20fc00u) == 0x1e200800u)
        return fp_multiply;
      if ((opcode & 0xff20fc00u) == 0x1e201800u)
        return fp_divide;
      if ((opcode & 0xff3ffc00u) == 0x1e21c000u)
        return fp_sqrt;
      if ((opcode & 0xff000000u) == 0x1f000000u) // FMADD, FMSUB and negated forms
        return fp_fma;
      return fp;
    }
    if ((opcode & 0x0e000000u) == 0x0e000000u) // remaining Advanced SIMD / FP group
      return classify_vector(opcode);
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
    overlap_load = cfg.value<bool>(base + "early_load", false);
    forward_latency = cfg.value<unsigned>(base + "store_forward_latency", 0);
    pair_agu_cost = cfg.positive_value<unsigned>(base + "pair_agu_cost", 2);
    units[integer] = make_unit("integer", 1, 1, 3);
    logical_shifted_latency = cfg.positive_value<unsigned>(base + "logical_shifted.latency", units[integer].latency);
    units[multiply] = make_unit("multiply", 3, 1, 1);
    units[divide] = make_unit("divide", 12, 12, 1);
    units[fp] = make_unit("fp", 4, 1, 2);
    units[simd] = make_unit("simd", 3, 1, 2);
    units[agu] = make_unit("agu", 1, 1, 2);
    fp_simd_ports = cfg.value<uint16_t>(base + "fp_simd_ports", 0);
    fp_simd_issued = 0;

    // A zero port count borrows the parent queue and its interval. The
    // latency can still be overridden independently on each operation.
    const auto specialize = [&](kind group, const char* name) {
      const auto key = base + name + ".";
      const auto ports = cfg.value<uint16_t>(key + "ports", 0);
      const auto latency = cfg.positive_value<unsigned>(key + "latency", units[parent(group)].latency);
      const auto interval = cfg.positive_value<unsigned>(key + "initiation_interval", 1);
      if (ports == 0 && interval != 1)
        throw std::runtime_error("runtime config: " + key + "initiation_interval requires a positive " + key + "ports");
      units[group] = unit{latency, interval, std::vector<uint64_t>(ports)};
    };
    specialize(fp_multiply, "fp_multiply");
    specialize(fp_divide, "fp_divide");
    specialize(fp_sqrt, "fp_sqrt");
    specialize(fp_fma, "fp_fma");
    specialize(simd_fp_add, "simd_fp_add");
    specialize(simd_fp_multiply, "simd_fp_multiply");
    specialize(simd_divide, "simd_divide");
    specialize(simd_sqrt, "simd_sqrt");
    specialize(simd_fma, "simd_fma");
    if (pair_agu_cost > 2 || pair_agu_cost > units[agu].ready.size())
      throw std::runtime_error("runtime config: " + base + "pair_agu_cost must be 1 or 2 and cannot exceed " + base + "agu.ports");
  }

  [[nodiscard]] bool enabled() const { return active; }
  [[nodiscard]] bool early_load() const { return active && overlap_load; }
  [[nodiscard]] unsigned store_forward_latency() const { return active ? forward_latency : 0; }

  [[nodiscard]] unsigned latency(uint32_t opcode, bool has_memory) const
  {
    if (!active)
      return 0;
    // Logical (shifted register) shares integer issue ports. Bits 15:10
    // encode the shift amount. W-register forms reserve imm6[5] = 1.
    if (!has_memory && (opcode & 0x1f000000u) == 0x0a000000u) {
      const auto amount = (opcode >> 10) & 63u;
      if (amount != 0 && (amount < 32 || (opcode >> 31) != 0))
        return logical_shifted_latency;
    }
    return units[classify(opcode, has_memory)].latency;
  }

  [[nodiscard]] bool issue(uint32_t opcode, uint64_t cycle, bool has_memory)
  {
    if (!active)
      return true;
    // Load/store register pair, including FP/SIMD pairs and non-temporal forms.
    const bool pair = has_memory && (opcode & 0x3a000000u) == 0x28000000u;
    const auto group = classify(opcode, has_memory);
    auto& resource = units[units[group].ready.empty() ? parent(group) : group];
    if (group < fp || fp_simd_ports == 0)
      return resource.issue(cycle, pair ? pair_agu_cost : 1);

    // A failed reservation must consume neither the local port nor the
    // shared FP/SIMD budget. Reconfiguration starts a new budget.
    if (cycle != fp_simd_cycle) {
      fp_simd_cycle = cycle;
      fp_simd_issued = 0;
    }
    if (fp_simd_issued == fp_simd_ports || !resource.issue(cycle, 1))
      return false;
    ++fp_simd_issued;
    return true;
  }
};
} // namespace champsim::aarch64

#endif
