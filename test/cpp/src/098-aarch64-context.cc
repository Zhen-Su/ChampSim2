#include <catch.hpp>
#include <cstdint>

#include "instruction.h"
#include "trace_instruction.h"
#include "tracereader.h"

namespace
{
input_instr_v2 context_record(branch_type type = NOT_BRANCH)
{
  input_instr_v2 raw{};
  raw.ip = 0x1000;
  raw.is_branch = raw.branch_taken = type != NOT_BRANCH;
  raw.reserved[champsim::TRACE_RESERVED_BRANCH_TYPE] = static_cast<unsigned char>(type);
  raw.reserved[champsim::TRACE_RESERVED_FEATURES] = champsim::TRACE_FEATURE_EXPLICIT_BRANCH_TYPE | champsim::TRACE_FEATURE_AARCH64 |
                                                   champsim::TRACE_FEATURE_AARCH64_METADATA | champsim::TRACE_FEATURE_AARCH64_CONTEXT;
  return raw;
}

auto context_tail(input_instr_v2& raw) { return raw.source_memory_value[3] + champsim::TRACE_AARCH64_METADATA_OFFSET; }

void put_address(unsigned char* dst, uint64_t value)
{
  for (unsigned i = 0; i < 8; ++i)
    dst[i] = static_cast<unsigned char>(value >> (8 * i));
}

auto with_successor(const input_instr_v2& raw)
{
  input_instr_v2 next{};
  next.ip = 0xb000;
  return champsim::apply_branch_target(ooo_model_instr{0, raw}, ooo_model_instr{0, next});
}
} // namespace

TEST_CASE("A64 saved branch targets survive a discontinuous successor and coexist with a fetch PA", "[a64-context]")
{
  const auto target = GENERATE(0ULL, 0x123456789abcULL);
  auto raw = context_record(BRANCH_DIRECT_JUMP);
  auto* tail = context_tail(raw);
  tail[0] = 2 | 4;
  put_address(tail + 8, 0x112233440000);
  put_address(tail + 16, target);
  const auto instr = with_successor(raw);
  CHECK(instr.arm_fixed_target);
  CHECK(instr.branch_taken);
  CHECK(instr.branch_target == champsim::address{target});
  CHECK(instr.arm_fetch_physical);
  CHECK(instr.arm_fetch_pa == champsim::address{0x112233440000});
}

TEST_CASE("A64 unresolved branches retain their dependencies without adopting the next PC", "[a64-context]")
{
  auto raw = context_record(BRANCH_INDIRECT);
  raw.source_registers[0] = 70;
  raw.destination_registers[0] = champsim::REG_INSTRUCTION_POINTER;
  context_tail(raw)[0] = 1 | 4; // An explicitly mapped PA zero is valid.
  const auto instr = with_successor(raw);
  CHECK(instr.arm_unknown_branch);
  CHECK_FALSE(instr.is_branch);
  CHECK_FALSE(instr.branch_taken);
  CHECK(instr.branch == NOT_BRANCH);
  CHECK(instr.branch_target == champsim::address{});
  CHECK(instr.arm_fetch_physical);
  CHECK(instr.arm_fetch_pa == champsim::address{});
  REQUIRE(instr.source_registers.size() == 1);
  CHECK(instr.source_registers.front() == 70);
  REQUIRE(instr.destination_registers.size() == 1);
  CHECK(instr.destination_registers.front() == champsim::REG_INSTRUCTION_POINTER);
}

TEST_CASE("Older V2 records ignore context-shaped value bytes and use the successor PC", "[a64-context]")
{
  auto raw = context_record(BRANCH_INDIRECT);
  const auto missing = GENERATE(champsim::TRACE_FEATURE_AARCH64_CONTEXT, champsim::TRACE_FEATURE_AARCH64_METADATA, champsim::TRACE_FEATURE_AARCH64);
  raw.reserved[champsim::TRACE_RESERVED_FEATURES] &= static_cast<unsigned char>(~missing);
  auto* tail = context_tail(raw);
  tail[0] = 7;
  put_address(tail + 8, 0x4000);
  put_address(tail + 16, 0x8000);
  const auto instr = with_successor(raw);
  CHECK_FALSE(instr.arm_fixed_target);
  CHECK_FALSE(instr.arm_unknown_branch);
  CHECK_FALSE(instr.arm_fetch_physical);
  CHECK(instr.branch == BRANCH_INDIRECT);
  CHECK(instr.branch_target == champsim::address{0xb000});
}

TEST_CASE("A64 page continuations distinguish physical page zero from an unknown second page", "[a64-context]")
{
  auto raw = context_record();
  raw.source_memory[0] = PAGE_SIZE - 4;
  raw.source_memory_pa[0] = 3 * PAGE_SIZE - 4;
  raw.source_memory_size[0] = 8;
  raw.source_memory_value[0][champsim::TRACE_AARCH64_METADATA_OFFSET + 4] = 1;
  auto* tail = context_tail(raw);
  tail[1] = 1;
  tail[3] = static_cast<unsigned char>(LOG2_PAGE_SIZE);
  SECTION("Valid continuation")
  {
    const auto pa = GENERATE(0ULL, 0x123456780000ULL);
    put_address(raw.destination_memory_value[0] + champsim::TRACE_AARCH64_METADATA_OFFSET, pa);
    const auto instr = with_successor(raw);
    REQUIRE(instr.num_loads() == 2);
    const auto& fragments = instr.arm_memory.fragments;
    CHECK(fragments[0].physical);
    CHECK(fragments[0].pa == champsim::address{3 * PAGE_SIZE - 4});
    CHECK(fragments[1].va == champsim::address{PAGE_SIZE});
    CHECK(fragments[1].physical);
    CHECK(fragments[1].pa == champsim::address{pa});
  }
  SECTION("Missing continuation")
  {
    tail[1] = 0;
    const auto instr = with_successor(raw);
    REQUIRE(instr.num_loads() == 2);
    CHECK_FALSE(instr.arm_memory.fragments.back().physical);
  }
  SECTION("Wrong page size")
  {
    tail[3] = LOG2_PAGE_SIZE == 12 ? 14 : 12;
    CHECK_THROWS_WITH(with_successor(raw), Catch::Matchers::ContainsSubstring("configured page size"));
  }
}
