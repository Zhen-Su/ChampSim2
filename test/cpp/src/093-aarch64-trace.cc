#include <catch.hpp>
#include <vector>

#include "cache.h"
#include "ooo_cpu.h"
#include "trace_instruction.h"

namespace
{
using registers = std::vector<PHYSICAL_REGISTER_ID>;
constexpr auto sp = champsim::REG_STACK_POINTER;
constexpr auto legacy_features = champsim::TRACE_FEATURE_EXPLICIT_BRANCH_TYPE | champsim::TRACE_FEATURE_FLAGS_REGISTER;

input_instr_v2 record(unsigned char features)
{
  input_instr_v2 raw{};
  raw.ip = 0x1000;
  raw.reserved[champsim::TRACE_RESERVED_BRANCH_TYPE] = NOT_BRANCH;
  raw.reserved[champsim::TRACE_RESERVED_FEATURES] = features;
  return raw;
}

struct trace_core {
  CACHE l1i{champsim::cache_builder{}.sets(1).ways(1)};
  O3_CPU cpu{champsim::core_builder{}.l1i(&l1i).register_file_size(128)};

  trace_core() { cpu.warmup = false; }
};
} // namespace

TEST_CASE("V2 extended register slots are independent of the AArch64 feature")
{
  STATIC_REQUIRE(champsim::TRACE_FEATURE_AARCH64 == 0x04);
  STATIC_REQUIRE(champsim::TRACE_FEATURE_EXTENDED_REGISTERS == 0x08);
  auto raw = record(champsim::TRACE_FEATURE_EXTENDED_REGISTERS);
  raw.destination_registers[0] = 64;
  raw.destination_registers[1] = 65;
  raw.source_registers[0] = 70;
  raw.source_registers[1] = 71;
  raw.source_registers[2] = 72;
  raw.source_registers[3] = 73;

  SECTION("All five remaining reserved bytes are usable in wire order")
  {
    raw.reserved[3] = 66;
    raw.reserved[4] = 67;
    raw.reserved[5] = 68;
    raw.reserved[6] = 74;
    raw.reserved[7] = 75;
    const ooo_model_instr instr{0, raw};
    CHECK_FALSE(instr.is_aarch64);
    CHECK((instr.destination_registers == registers{64, 65, 66, 67, 68}));
    CHECK((instr.source_registers == registers{70, 71, 72, 73, 74, 75}));
  }

  SECTION("Duplicates are suppressed within each operand list only")
  {
    raw.reserved[3] = 64;
    raw.reserved[4] = 70;
    raw.reserved[5] = 70;
    raw.reserved[6] = 71;
    raw.reserved[7] = 65;
    const ooo_model_instr instr{0, raw};
    CHECK((instr.destination_registers == registers{64, 65, 70}));
    CHECK((instr.source_registers == registers{70, 71, 72, 73, 65}));
  }
}

TEST_CASE_METHOD(trace_core, "V2 stack pointer folding depends on the AArch64 feature, even for tracer id 4")
{
  const auto features = GENERATE(0, legacy_features, legacy_features | champsim::TRACE_FEATURE_AARCH64);
  const auto memory = GENERATE(false, true);
  CAPTURE(features, memory);
  auto raw = record(static_cast<unsigned char>(features));
  raw.reserved[champsim::TRACE_RESERVED_TRACER_ID] = 4;
  raw.reserved[3] = 80;
  raw.reserved[7] = 81;
  raw.destination_registers[0] = sp;
  raw.source_registers[0] = sp; // ADD/SUB SP, SP, #imm
  if (memory) {
    raw.source_registers[1] = 93; // STP X29, X30, [SP, #-16]!
    raw.source_registers[2] = 94;
    raw.destination_memory[0] = 0x2000;
  }

  ooo_model_instr instr{0, raw};
  const bool aarch64 = (features & champsim::TRACE_FEATURE_AARCH64) != 0;
  CHECK(instr.is_aarch64 == aarch64);
  REQUIRE(instr.destination_registers == registers{sp});
  cpu.do_init_instruction(instr);
  CHECK(instr.destination_registers == (aarch64 ? registers{sp} : registers{}));
  CHECK(instr.source_registers == (memory ? registers{sp, 93, 94} : registers{sp}));
}

TEST_CASE_METHOD(trace_core, "AArch64 extended SP writeback blocks an extended source until the producer completes")
{
  constexpr auto features = legacy_features | champsim::TRACE_FEATURE_AARCH64 | champsim::TRACE_FEATURE_EXTENDED_REGISTERS;
  auto load = record(features); // LDP X29, X30, [SP], #16
  load.destination_registers[0] = 93;
  load.destination_registers[1] = 94;
  load.reserved[3] = sp;
  load.source_registers[0] = sp;
  load.source_memory[0] = 0x2000;
  auto use = record(features);
  use.ip += 4;
  use.reserved[7] = sp; // A zero in the preceding slot must not terminate the list.

  ooo_model_instr producer{0, load}, consumer{0, use};
  producer.instr_id = 1;
  consumer.instr_id = 2;
  cpu.do_init_instruction(producer);
  cpu.do_init_instruction(consumer);
  REQUIRE((producer.destination_registers == registers{93, 94, sp}));
  REQUIRE(consumer.source_registers == registers{sp});
  cpu.do_scheduling(producer);
  cpu.do_scheduling(consumer);
  CHECK(consumer.source_registers.front() == producer.destination_registers.back());
  CHECK(cpu.reg_allocator.count_reg_dependencies(consumer) == 1);
  cpu.do_complete_execution(producer);
  CHECK(cpu.reg_allocator.count_reg_dependencies(consumer) == 0);
}

TEST_CASE_METHOD(trace_core, "An explicit AArch64 direct call writes the link register without a stack dependency")
{
  auto raw = record(legacy_features | champsim::TRACE_FEATURE_AARCH64);
  raw.reserved[champsim::TRACE_RESERVED_BRANCH_TYPE] = BRANCH_DIRECT_CALL;
  raw.is_branch = 1;
  raw.branch_taken = 1;
  raw.destination_registers[0] = 94;
  raw.destination_registers[1] = champsim::REG_INSTRUCTION_POINTER;
  ooo_model_instr instr{0, raw};
  cpu.do_init_instruction(instr);
  CHECK(instr.branch == BRANCH_DIRECT_CALL);
  CHECK(instr.is_branch);
  CHECK(instr.branch_taken);
  CHECK(instr.source_registers.empty());
  CHECK((instr.destination_registers == registers{94, champsim::REG_INSTRUCTION_POINTER}));
}
