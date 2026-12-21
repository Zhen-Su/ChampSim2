#include <catch.hpp>

#include "aarch64_order.h"
#include "cache.h"
#include "ooo_cpu.h"

namespace
{
using champsim::aarch64::decode_order;
using champsim::aarch64::ordering;
constexpr uint32_t dmb = 0xd5033bbf;
constexpr uint32_t dsb = 0xd5033f9f;
constexpr uint32_t isb = 0xd5033fdf;
constexpr uint32_t ldar = 0xc8dffc20;
constexpr uint32_t stlr = 0xc89ffc20;
constexpr uint32_t ldadd = 0xf8200022;

struct order_core {
  CACHE icache{champsim::cache_builder{}.sets(1).ways(1)};
  champsim::channel bus{8, 8, 8, champsim::data::bits{6}, false};
  O3_CPU cpu{champsim::core_builder{}.l1i(&icache).data_queues(&bus).execute_width(champsim::bandwidth::maximum_type{6})};

  order_core() { cpu.warmup = false; }
  ooo_model_instr& add(uint32_t opcode, bool read = false, bool write = false)
  {
    input_instr_v2 raw{};
    raw.reserved[1] = champsim::TRACE_FEATURE_AARCH64 | champsim::TRACE_FEATURE_AARCH64_METADATA;
    auto* meta = raw.source_memory_value[0] + 16;
    for (unsigned i = 0; i < 4; ++i)
      meta[i] = static_cast<unsigned char>(opcode >> (i * 8));
    if (read) {
      raw.source_memory[0] = 0x1000;
      raw.source_memory_pa[0] = 0x4000;
      raw.source_memory_size[0] = 8;
      meta[4] = 1;
    }
    if (write) {
      raw.destination_memory[0] = 0x1000;
      raw.destination_memory_pa[0] = 0x4000;
      raw.destination_memory_size[0] = 8;
      meta[5] = 1;
    }
    auto& inst = cpu.ROB.emplace_back(0, raw);
    inst.scheduled = true;
    inst.instr_id = cpu.ROB.size();
    return inst;
  }
};
} // namespace

TEST_CASE("A64 order decoder recognizes acquire, release, LL/SC and LSE")
{
  CHECK(decode_order(ldar) == ordering::acquire);
  CHECK(decode_order(0xf8bfc020) == ordering::acquire); // LDAPR
  CHECK(decode_order(stlr) == ordering::release);
  CHECK(decode_order(0xc85f7c20) == ordering::exclusive_load);
  CHECK(decode_order(0xc802fc20) == ordering::exclusive_store);
  CHECK(decode_order(0xd5033f5f) == ordering::clear);
  CHECK(decode_order(0xc8a07c22) == ordering::atomic); // CAS
  CHECK(decode_order(0x48207c82) == ordering::atomic); // CASP
  CHECK(decode_order(ldadd) == ordering::atomic);
  CHECK(decode_order(0xf8208022) == ordering::atomic); // SWP
  CHECK(decode_order(0xf9400022) == ordering::normal);
  CHECK(decode_order(0xd503201f) == ordering::normal);
}

TEST_CASE_METHOD(order_core, "A64 fences wait for prior memory, with DSB also holding younger arithmetic")
{
  const auto barrier = GENERATE(dmb, dsb);
  auto& load = add(0xf9400022, true);
  auto& fence = add(barrier);
  auto& use = add(0xf9400022, true);
  auto& alu = add(0x8b020020);
  cpu.execute_instruction();
  CHECK(load.executed);
  CHECK_FALSE(fence.executed);
  CHECK_FALSE(use.executed);
  CHECK(alu.executed == (barrier == dmb));
  load.completed = true;
  cpu.execute_instruction();
  REQUIRE(fence.executed);
  CHECK_FALSE(use.executed);
  fence.completed = true;
  cpu.execute_instruction();
  CHECK(use.executed);
  CHECK(alu.executed);
}

TEST_CASE_METHOD(order_core, "A64 release waits for store drain and acquire blocks younger memory")
{
  auto& release = add(stlr, false, true);
  cpu.SQ.emplace_back(champsim::address{0x2000}, 0, champsim::address{}, release.asid);
  cpu.execute_instruction();
  CHECK_FALSE(release.executed);
  cpu.SQ.clear();
  cpu.execute_instruction();
  CHECK(release.executed);
  release.completed = true;
  auto& acquire = add(ldar, true);
  auto& load = add(0xf9400022, true);
  cpu.execute_instruction();
  REQUIRE(acquire.executed);
  CHECK_FALSE(load.executed);
  acquire.completed = true;
  cpu.execute_instruction();
  CHECK(load.executed);
}

TEST_CASE_METHOD(order_core, "A64 ISB restarts fetch only on completion")
{
  auto& barrier = add(isb);
  cpu.do_init_instruction(barrier);
  CHECK(cpu.waiting_for_isb);
  cpu.do_complete_execution(barrier);
  CHECK_FALSE(cpu.waiting_for_isb);
}

TEST_CASE_METHOD(order_core, "Atomic replay serializes shared physical lines until cache queue acceptance")
{
  const bool io_tail = GENERATE(false, true);
  auto& atomic = add(ldadd, true, true);
  if (io_tail)
    atomic.arm_memory.append(0x2000, 0, 8, false, true);
  cpu.atomic_lines = std::make_shared<champsim::aarch64::atomic_lines>();
  cpu.do_memory_scheduling(atomic);
  cpu.execute_instruction();
  REQUIRE(cpu.atomic_lines->conflicts(1, atomic.arm_memory));
  CHECK_FALSE(cpu.atomic_lines->conflicts(0, atomic.arm_memory));
  auto unrelated = atomic.arm_memory;
  for (auto& access : unrelated.fragments)
    access.pa = champsim::address{0x5000};
  CHECK_FALSE(cpu.atomic_lines->conflicts(1, unrelated));
  REQUIRE(cpu.do_complete_store(cpu.SQ.front()));
  if (io_tail) {
    REQUIRE(cpu.atomic_lines->conflicts(1, atomic.arm_memory));
    REQUIRE(cpu.do_complete_store(cpu.SQ.back()));
  }
  CHECK_FALSE(cpu.atomic_lines->conflicts(1, atomic.arm_memory));
}
