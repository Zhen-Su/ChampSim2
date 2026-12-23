#include <catch.hpp>

#include "cache.h"
#include "ooo_cpu.h"

namespace
{
struct memory_core {
  CACHE l1i{champsim::cache_builder{}.sets(1).ways(1)};
  champsim::channel fetch;
  champsim::channel bus{8, 8, 8, champsim::data::bits{6}, false};
  O3_CPU core{champsim::core_builder{}.l1i(&l1i).fetch_queues(&fetch).data_queues(&bus).register_file_size(16).lq_size(16).sq_size(16).l1d_bandwidth(champsim::bandwidth::maximum_type{4})};

  memory_core() { core.warmup = false; }

  ooo_model_instr& enqueue(input_instr_v2 record)
  {
    core.ROB.emplace_back(0, record);
    auto& instr = core.ROB.back();
    instr.instr_id = core.ROB.size();
    core.do_memory_scheduling(instr);
    return instr;
  }
};

input_instr_v2 arm_access(uint64_t va, uint64_t pa, uint8_t width, bool store = false)
{
  input_instr_v2 record{};
  record.reserved[1] = champsim::TRACE_FEATURE_AARCH64 | champsim::TRACE_FEATURE_AARCH64_METADATA;
  auto* metadata = record.source_memory_value[0] + champsim::TRACE_AARCH64_METADATA_OFFSET;
  metadata[store ? 5 : 4] = 1;
  if (store) {
    record.destination_memory[0] = va;
    record.destination_memory_pa[0] = pa;
    record.destination_memory_size[0] = width;
  } else {
    record.source_memory[0] = va;
    record.source_memory_pa[0] = pa;
    record.source_memory_size[0] = width;
  }
  return record;
}
} // namespace

TEST_CASE_METHOD(memory_core, "A64 store combining respects byte ranges and ordering boundaries")
{
  core.combine_stores = true;
  const auto store = arm_access(0x1000, 0x2000, 8, true);
  enqueue(store);
  const auto group = core.SQ.back().store_group;
  REQUIRE(group != 0);
  enqueue(arm_access(0x1000, 0x2000, 8));
  enqueue(store);
  REQUIRE(core.SQ.back().store_group == group);

  SECTION("Other bytes in the same physical line") { enqueue(arm_access(0x1008, 0x2008, 8, true)); }
  SECTION("Partial overwrite") { enqueue(arm_access(0x1000, 0x2000, 4, true)); }
  SECTION("Another PA") { enqueue(arm_access(0x1000, 0x3000, 8, true)); }
  SECTION("Physical alias") { enqueue(arm_access(0x4000, 0x2000, 8, true)); }
  SECTION("Unrelated load") { enqueue(arm_access(0x1080, 0x2080, 8)); }
  SECTION("Synchronization without memory operands")
  {
    input_instr_v2 fence{};
    fence.reserved[1] = store.reserved[1];
    auto* meta = fence.source_memory_value[0] + champsim::TRACE_AARCH64_METADATA_OFFSET;
    meta[0] = 0xbf;
    meta[1] = 0x3b;
    meta[2] = 0x03;
    meta[3] = 0xd5; // DMB ISH
    enqueue(fence);
  }
  SECTION("Release store")
  {
    auto ordered = store;
    auto* meta = ordered.source_memory_value[0] + champsim::TRACE_AARCH64_METADATA_OFFSET;
    meta[0] = 0x20;
    meta[1] = 0xfc;
    meta[2] = 0x9f;
    meta[3] = 0xc8; // STLR X0,[X1]
    enqueue(ordered);
    CHECK(core.SQ.back().store_group == 0);
  }
  SECTION("No trace PA")
  {
    core.use_trace_pa = false;
    enqueue(store);
    CHECK(core.SQ.back().store_group == 0);
    core.use_trace_pa = true;
  }
  enqueue(store);
  CHECK(core.SQ.back().store_group != group);
}

TEST_CASE_METHOD(memory_core, "A64 early load overlaps AGU work with queue admission only on ordinary loads")
{
  champsim::runtime_config cfg;
  cfg.set("test.aarch64.enabled=true");
  auto raw = arm_access(0x1000, 0x2000, 8);
  auto* meta = raw.source_memory_value[0] + champsim::TRACE_AARCH64_METADATA_OFFSET;
  meta[0] = 0x20;
  meta[2] = 0x40;
  meta[3] = 0xf9; // LDR X0, [X1]

  bool expect_early = false;
  bool expect_request = false;
  SECTION("Default queue timing") {}
  SECTION("Load enters the data queue during a one-cycle AGU operation") {
    cfg.set("test.aarch64.early_load=true");
    expect_early = true;
    expect_request = true;
  }
  SECTION("A longer AGU still waits until its last cycle") {
    cfg.set("test.aarch64.early_load=true");
    cfg.set("test.aarch64.agu.latency=2");
    expect_early = true;
  }
  SECTION("An acquire retains normal timing") {
    cfg.set("test.aarch64.early_load=true");
    meta[1] = 0xfc;
    meta[2] = 0xdf;
    meta[3] = 0xc8; // LDAR X0, [X1]
  }
  SECTION("A device access never enters the L1D") {
    cfg.set("test.aarch64.early_load=true");
    meta[6] = 1;
  }
  SECTION("A load with no opcode metadata keeps its original timing") {
    cfg.set("test.aarch64.early_load=true");
    raw.reserved[1] = champsim::TRACE_FEATURE_AARCH64;
  }
  core.arm_execution.configure(cfg, "test");
  auto& load = enqueue(raw);
  core.do_execution(load);
  REQUIRE(core.LQ[0].has_value());
  CHECK(core.LQ[0]->early_load == expect_early);
  CHECK((core.LQ[0]->ready_time < load.ready_time) == expect_early);
  core.operate_lsq();
  CHECK(bus.RQ.empty() == !expect_request);
  CHECK_FALSE(load.completed);
}

TEST_CASE_METHOD(memory_core, "An A64 load crossing a line waits for both physical blocks")
{
  auto& load = enqueue(arm_access(0x1038, 0x3038, 16));
  REQUIRE(load.num_loads() == 2);
  REQUIRE(core.LQ[0]->width == 8);
  REQUIRE(core.LQ[1]->width == 8);
  REQUIRE(core.LQ[1]->virtual_address == champsim::address{0x1040});
  for (auto& entry : core.LQ) {
    if (entry) {
      REQUIRE(core.execute_load(*entry));
      entry->fetch_issued = true;
    }
  }
  REQUIRE(bus.RQ.size() == 2);
  CHECK_FALSE(bus.RQ[1].is_translated);
  CHECK(bus.RQ[1].trace_pa_valid);
  CHECK(bus.RQ[1].trace_pa == champsim::address{0x3040});
  for (auto i : {1u, 0u}) {
    auto req = bus.RQ[i];
    req.address = req.trace_pa;
    bus.returned.emplace_back(req);
    core.handle_memory_return();
    CHECK(load.completed_mem_ops == 2 - i);
  }
}

TEST_CASE_METHOD(memory_core, "Only A64 fragments included in a physical alias response finish")
{
  auto raw = arm_access(0x1000, 0x3000, 8);
  raw.source_memory[1] = 0x2000;
  raw.source_memory_pa[1] = 0x3000;
  raw.source_memory_size[1] = 8;
  raw.source_memory_value[0][20] = 3;
  auto& first = enqueue(raw);
  auto& retry = enqueue(arm_access(0x4000, 0x3000, 8));
  for (auto& entry : core.LQ) {
    if (entry) {
      REQUIRE(core.execute_load(*entry));
      entry->fetch_issued = true;
    }
  }
  REQUIRE(bus.RQ.size() == 3);
  auto respond = [&](std::size_t index, bool merged) {
    auto req = bus.RQ.at(index);
    req.address = req.trace_pa;
    if (merged)
      req.instr_depend_on_me.push_back(bus.RQ[2].instr_depend_on_me.at(0));
    bus.returned.emplace_back(req);
    core.handle_memory_return();
  };
  respond(0, false);
  CHECK(first.completed_mem_ops == 1);
  CHECK(retry.completed_mem_ops == 0);
  REQUIRE(core.LQ[1].has_value());
  REQUIRE(core.LQ[2].has_value());
  respond(1, true);
  CHECK(first.completed_mem_ops == 2);
  CHECK(retry.completed_mem_ops == 1);
}

TEST_CASE_METHOD(memory_core, "A64 page crossings never assume the second physical page is adjacent")
{
  const auto& store = enqueue(arm_access(0x1ff8, 0x3ff8, 16, true));
  REQUIRE(store.num_stores() == 2);
  REQUIRE(core.SQ.size() == 2);
  CHECK(core.SQ[0].trace_pa_valid);
  CHECK_FALSE(core.SQ[1].trace_pa_valid);
  CHECK(core.SQ[1].virtual_address == champsim::address{0x2000});
  CHECK(core.do_complete_store(core.SQ[1]));
  CHECK_FALSE(bus.WQ.front().trace_pa_valid);
}

TEST_CASE_METHOD(memory_core, "A64 store forwarding requires complete coverage by the youngest overlapping store")
{
  enqueue(arm_access(0x1000, 0x3000, 8, true));
  SECTION("Physical alias with a smaller, fully covered read") {
    auto& load = enqueue(arm_access(0x9004, 0x3004, 4));
    REQUIRE(core.LQ[0]->producer_id == 1);
    core.do_finish_store(core.SQ[0]);
    CHECK_FALSE(core.LQ[0].has_value());
    CHECK(load.completed_mem_ops == 1);
  }
  SECTION("Younger partial store requires a cache access after data becomes ready") {
    enqueue(arm_access(0x1004, 0x3004, 4, true));
    auto& load = enqueue(arm_access(0x1000, 0x3000, 8));
    REQUIRE(core.LQ[0]->producer_id == 2);
    core.do_finish_store(core.SQ[0]);
    core.do_finish_store(core.SQ[1]);
    CHECK(load.completed_mem_ops == 0);
    REQUIRE(core.LQ[0].has_value());
    CHECK(core.LQ[0]->producer_id == std::numeric_limits<uint64_t>::max());
  }
  SECTION("Same address wider read cannot be satisfied") {
    core.SQ.front().fetch_issued = true;
    auto& load = enqueue(arm_access(0x1000, 0x3000, 16));
    CHECK(load.completed_mem_ops == 0);
    REQUIRE(core.LQ[0].has_value());
    CHECK(core.LQ[0]->partial_overlap);
  }
  SECTION("An unrelated physical mapping never forwards") {
    enqueue(arm_access(0x1000, 0x4000, 8));
    CHECK(core.SQ.front().lq_depend_on_me.empty());
  }
}

TEST_CASE_METHOD(memory_core, "A64 forwarding waits for both address and data without delaying base writeback")
{
  champsim::runtime_config cfg;
  cfg.set("test.aarch64.enabled=true");
  cfg.set("test.aarch64.store_forward_latency=4");
  core.arm_execution.configure(cfg, "test");
  const bool data_first = GENERATE(true, false);
  enqueue(arm_access(0x1000, 0x3000, 8, true));
  if (data_first) {
    core.do_finish_store(core.SQ.front());
    core.SQ.front().fetch_issued = true;
  }
  auto raw = arm_access(0x2000, 0x3000, 8);
  raw.source_registers[0] = 65;
  raw.destination_registers[0] = 64;
  raw.destination_registers[1] = 65;
  auto* meta = raw.source_memory_value[0] + champsim::TRACE_AARCH64_METADATA_OFFSET;
  meta[0] = 0x20;
  meta[1] = 0x84;
  meta[2] = 0x40;
  meta[3] = 0xf8; // LDR X0, [X1], #8
  auto& load = enqueue(raw);
  core.do_init_instruction(load);
  REQUIRE(load.arm_base_destination == 1);
  core.do_scheduling(load);
  if (data_first)
    core.current_time += 3 * core.clock_period;
  core.do_execution(load);
  if (!data_first) {
    core.current_time += 3 * core.clock_period;
    core.do_finish_store(core.SQ.front());
  }
  REQUIRE(load.completed_mem_ops == 1);
  REQUIRE_FALSE(core.LQ[0].has_value());
  // At cycle four the later input becomes visible in both cases.
  core.current_time += core.clock_period;
  core.complete_inflight_instruction();
  CHECK(core.reg_allocator.isValid(load.destination_registers[1]));
  CHECK_FALSE(core.reg_allocator.isValid(load.destination_registers[0]));
  core.current_time += 3 * core.clock_period;
  core.complete_inflight_instruction();
  CHECK_FALSE(load.completed);
  core.current_time += core.clock_period;
  core.complete_inflight_instruction();
  CHECK(load.completed);
  CHECK(core.reg_allocator.isValid(load.destination_registers[0]));
  CHECK(bus.RQ.empty());
}

TEST_CASE_METHOD(memory_core, "A64 split loads overlap forwarding delays from multiple store fragments")
{
  champsim::runtime_config cfg;
  cfg.set("test.aarch64.enabled=true");
  cfg.set("test.aarch64.store_forward_latency=4");
  core.arm_execution.configure(cfg, "test");
  enqueue(arm_access(0x1038, 0x3038, 16, true));
  auto& load = enqueue(arm_access(0x1038, 0x3038, 16));
  core.do_execution(load);
  REQUIRE(core.SQ.size() == 2);
  core.do_finish_store(core.SQ[0]);
  core.current_time += 2 * core.clock_period;
  core.do_finish_store(core.SQ[1]);
  REQUIRE(load.completed_mem_ops == 2);
  core.current_time += 4 * core.clock_period;
  core.complete_inflight_instruction();
  CHECK_FALSE(load.completed);
  core.current_time += core.clock_period;
  core.complete_inflight_instruction();
  CHECK(load.completed);
}

TEST_CASE_METHOD(memory_core, "A64 forwarding latency is opt-in and excludes partial overlaps")
{
  champsim::runtime_config cfg;
  auto raw = arm_access(0x1000, 0x3000, 8);
  SECTION("Default latency") { cfg.set("test.aarch64.enabled=true"); }
  SECTION("Disabled execution model") { cfg.set("test.aarch64.store_forward_latency=4"); }
  SECTION("Warmup") {
    cfg.set("test.aarch64.enabled=true");
    cfg.set("test.aarch64.store_forward_latency=4");
    core.warmup = true;
  }
  SECTION("Missing opcode") {
    cfg.set("test.aarch64.enabled=true");
    cfg.set("test.aarch64.store_forward_latency=4");
    raw.reserved[1] = champsim::TRACE_FEATURE_AARCH64;
  }
  SECTION("Only part of the load is covered") {
    cfg.set("test.aarch64.enabled=true");
    cfg.set("test.aarch64.store_forward_latency=4");
    raw.source_memory_size[0] = 16;
  }
  core.arm_execution.configure(cfg, "test");
  enqueue(arm_access(0x1000, 0x3000, 8, true));
  auto& load = enqueue(raw);
  core.do_execution(load);
  core.do_finish_store(core.SQ.front());
  CHECK(load.arm_forward_start == champsim::chrono::clock::time_point{});
  core.current_time += core.clock_period;
  core.complete_inflight_instruction();
  CHECK(load.completed == (raw.source_memory_size[0] == 8));
}

TEST_CASE_METHOD(memory_core, "A64 metadata preserves zero addresses, ASIDs, extra operands and device attributes")
{
  auto rec = arm_access(0, 0, 8);
  rec.reserved[1] |= champsim::TRACE_FEATURE_ASID | champsim::TRACE_FEATURE_EXTRA_MEMORY;
  auto* meta = rec.source_memory_value[0] + 16;
  meta[0] = 0x42;
  meta[3] = 0x31;
  meta[10] = 0x34;
  meta[11] = 0x12;
  meta[12] = 0x10;
  meta[28] = 8;
  meta[29] = 5; // device write
  auto& instr = enqueue(rec);
  REQUIRE(instr.arm_opcode == 0x31000042u);
  CHECK(instr.num_mem_ops() == 2);
  REQUIRE(core.LQ[0].has_value());
  CHECK(core.LQ[0]->trace_pa_valid);
  CHECK(core.LQ[0]->trace_pa == champsim::address{});
  CHECK((core.LQ[0]->asid == std::array<uint8_t, 2>{0x34, 0x12}));
  REQUIRE(core.SQ.size() == 1);
  CHECK(core.SQ[0].io);
  CHECK(core.do_complete_store(core.SQ[0]));
  CHECK(bus.WQ.empty());
#if CHAMPSIM_TRACE_MEMORY_VALUES
  CHECK(instr.source_memory_value[0][16] == 0);
#endif
}

TEST_CASE_METHOD(memory_core, "A64 address spaces separate DIB entries and virtual store forwarding")
{
  core.use_trace_pa = false;
  auto a = arm_access(0x2000, 0x3000, 4, true);
  auto b = arm_access(0x2000, 0x3000, 4);
  a.reserved[1] |= champsim::TRACE_FEATURE_ASID;
  b.reserved[1] |= champsim::TRACE_FEATURE_ASID;
  b.source_memory_value[0][26] = 1;
  core.do_dib_update(enqueue(a));
  auto& other = enqueue(b);
  core.do_check_dib(other);
  CHECK_FALSE(other.decoded);
  CHECK(core.SQ[0].lq_depend_on_me.empty());
}

TEST_CASE_METHOD(memory_core, "A64 records with seven stores preserve every address in callback order")
{
  auto raw = arm_access(0x1000, 0x2000, 8, true);
  raw.destination_memory[1] = 0x1008;
  raw.destination_memory_size[1] = 8;
  raw.reserved[1] |= champsim::TRACE_FEATURE_EXTRA_MEMORY;
  for (uint8_t i = 0; i < 5; ++i) {
    auto* slot = raw.source_memory_value[i / 2] + 28 + 18 * (i % 2);
    slot[0] = static_cast<uint8_t>(16 + 8 * i);
    slot[1] = 0x10;
    slot[16] = 8;
    slot[17] = 1;
  }
  auto& instr = enqueue(raw);
  CHECK(instr.num_stores() == 7);
  REQUIRE(core.SQ.size() == 7);
  for (std::size_t i = 0; i < 7; ++i)
    CHECK(core.SQ.at(i).virtual_address == champsim::address{0x1000 + 8 * i});
}

#if CHAMPSIM_TRACE_MEMORY_VALUES
TEST_CASE("A64 execution values require a captured load result and never expose metadata")
{
  auto raw = arm_access(0x1000, 0x2000, 8);
  raw.destination_registers[0] = 64;
  auto* meta = raw.source_memory_value[0] + 16;
  meta[0] = 0x20;
  meta[2] = 0x40;
  meta[3] = 0xf9; // LDR X0,[X1]
  CHECK_FALSE((ooo_model_instr{0, raw}.arm_load_value_valid));
  meta[8] = 1;
  CHECK((ooo_model_instr{0, raw}.arm_load_value_valid));
  meta[0] = 0xff;
  meta[1] = 0x87;
  meta[3] = 0xf8; // LDR XZR,[SP],#8
  raw.destination_registers[0] = champsim::REG_STACK_POINTER;
  CHECK_FALSE((ooo_model_instr{0, raw}.arm_load_value_valid));
}
#endif

TEST_CASE_METHOD(memory_core, "A64 pair AGU wakes the base before either data result is available")
{
  champsim::runtime_config cfg;
  cfg.set("test.aarch64.enabled=true");
  core.arm_execution.configure(cfg, "test");
  auto raw = arm_access(0x2000, 0x3000, 16);
  raw.reserved[1] |= champsim::TRACE_FEATURE_EXTENDED_REGISTERS;
  raw.destination_registers[0] = 93;
  raw.destination_registers[1] = 94;
  raw.reserved[3] = 6;
  raw.source_registers[0] = 6;
  auto* meta = raw.source_memory_value[0] + 16;
  meta[0] = 0xfd;
  meta[1] = 0x7b;
  meta[2] = 0xc1;
  meta[3] = 0xa8; // ldp x29, x30, [sp], #16
  auto& pair = core.ROB.emplace_back(0, raw);
  core.do_init_instruction(pair);
  REQUIRE(pair.num_loads() == 2);
  REQUIRE(pair.arm_base_destination == 2);
  core.do_scheduling(pair);
  core.do_execution(pair);
  pair.ready_time = {};
  core.complete_inflight_instruction();
  CHECK_FALSE(pair.completed);
  CHECK_FALSE(core.reg_allocator.isValid(pair.destination_registers[0]));
  CHECK_FALSE(core.reg_allocator.isValid(pair.destination_registers[1]));
  CHECK(core.reg_allocator.isValid(pair.destination_registers[2]));
}
