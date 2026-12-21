// Read the converter fixture using ChampSim2's own on-disk type and feature bits.
#include "trace_instruction.h"

#include <array>
#include <cstdio>
#include <iostream>

int main()
{
  static_assert(sizeof(input_instr_v2) == 512);
  std::array<input_instr_v2, 5> records{};
  if (!std::cin.read(reinterpret_cast<char*>(records.data()), sizeof(records)) || std::cin.peek() != EOF) {
    std::cerr << "Expected five complete v2 records\n";
    return 1;
  }

  // A zero branch type is a direct jump. It must not trigger legacy inference.
  constexpr std::array<int, 5> types{2, 7, 7, 2, 0};
  constexpr std::array<int, 5> taken{0, 0, 0, 1, 1};
  constexpr auto features = champsim::TRACE_FEATURE_EXPLICIT_BRANCH_TYPE | champsim::TRACE_FEATURE_FLAGS_REGISTER | champsim::TRACE_FEATURE_AARCH64 |
                            champsim::TRACE_FEATURE_AARCH64_METADATA;
  static_assert(champsim::TRACE_AARCH64_METADATA_OFFSET == 16);
  static_assert(champsim::TRACE_FEATURE_ASID == 0x20 && champsim::TRACE_FEATURE_EXTRA_MEMORY == 0x40);
  for (std::size_t i = 0; i < records.size(); ++i) {
    const auto& r = records[i];
    const auto expected = features | (i == 4 ? champsim::TRACE_FEATURE_AARCH64_CONTEXT : 0);
    if (r.reserved[champsim::TRACE_RESERVED_FEATURES] != expected || r.reserved[champsim::TRACE_RESERVED_BRANCH_TYPE] != types[i] ||
        r.reserved[champsim::TRACE_RESERVED_TRACER_ID] != 4 || r.is_branch != (types[i] != 7) || r.branch_taken != taken[i]) {
      std::cerr << "Unexpected branch fields at record " << i << '\n';
      return 1;
    }
  }

  const auto& load = records[1];
  const auto& store = records[2];
  const auto* load_meta = load.source_memory_value[0] + champsim::TRACE_AARCH64_METADATA_OFFSET;
  const auto* store_meta = store.source_memory_value[0] + champsim::TRACE_AARCH64_METADATA_OFFSET;
  if (load_meta[0] != 0x20 || load_meta[3] != 0xf8 || load_meta[4] != 1 || load_meta[6] != 0 || load_meta[8] != 1 ||
      store_meta[5] != 0 || store_meta[7] != 1 || store_meta[9] != 1) {
    std::cerr << "Unexpected A64 opcode, PA, MMIO or value-valid metadata\n";
    return 1;
  }
  if (records[0].source_registers[0] != 66 || records[0].destination_registers[0] != champsim::REG_INSTRUCTION_POINTER ||
      load.ip != 0x1004 || load.destination_registers[0] != 64 || load.source_memory[0] != 0x2000 || load.source_memory_pa[0] != 0x3000 ||
      load.source_memory_size[0] != 8 || load.source_memory_value[0][7] != 0x88 || store.privilege != 1 ||
      store.destination_memory[0] != 0x4000 || store.destination_memory_pa[0] != 0 || store.destination_memory_size[0] != 8 ||
      store.destination_memory_value[0][0] != 0x11) {
    std::cerr << "Unexpected A64 register, address, privilege or memory value\n";
    return 1;
  }
}
