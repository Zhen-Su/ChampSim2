#include <catch.hpp>
#include <limits>

#include "static_environment.h"
#include "vmem.h"

namespace
{
using bytes = champsim::data::bytes;
constexpr uint64_t base = 0x800000;

VirtualMemory make_vmem(uint64_t boundary, bytes capacity = bytes{0x1000000})
{
  return VirtualMemory{bytes{PAGE_SIZE}, 4, champsim::chrono::nanoseconds{10}, capacity, std::nullopt, boundary};
}
} // namespace

TEST_CASE("Synthetic pages and page-table roots stay in their DRAM partition", "[synthetic-base]")
{
  const auto boundary = GENERATE(as<uint64_t>{}, 0, base);
  auto vm = make_vmem(boundary);
  const champsim::page_number page{};
  CHECK(vm.available_ppages() == (0x1000000 - boundary - 0x100000) / PAGE_SIZE);
  CHECK(vm.get_pte_pa(0, page, 4).first == champsim::address{boundary});
  const auto root = vm.get_pte_pa(1, page, 4).first;
  CHECK(root >= champsim::address{boundary + 0x100000});
  CHECK(root < champsim::address{0x1000000});
  const auto address = champsim::address{vm.va_to_pa(0, page).first};
  CHECK(address >= champsim::address{boundary + 0x100000});
  CHECK(address < champsim::address{0x1000000});
  CHECK(address != root);
  CHECK_NOTHROW(vm.validate_trace_pa(champsim::address{base - 4}, 4));
  if (boundary == 0) {
    CHECK_NOTHROW(vm.validate_trace_pa(champsim::address{base}, 4));
  } else {
    CHECK_THROWS_WITH(vm.validate_trace_pa(champsim::address{base - 3}, 4), Catch::Matchers::ContainsSubstring("vmem.synthetic_base"));
    CHECK_THROWS_WITH(vm.validate_trace_pa(champsim::address{std::numeric_limits<uint64_t>::max()}, 8), Catch::Matchers::ContainsSubstring("guest PA"));
  }
}

TEST_CASE("A strict synthetic partition never wraps or recycles frames", "[synthetic-base]")
{
  const auto capacity = bytes{static_cast<bytes::rep>(base + 0x100000 + 2 * PAGE_SIZE)};
  VirtualMemory vm{bytes{PAGE_SIZE}, 4, champsim::chrono::nanoseconds{10}, capacity, 123, base};
  const champsim::page_number page{};
  const auto root = vm.get_pte_pa(0, page, 4).first;
  const auto data = vm.va_to_pa(0, page).first;
  const auto table = vm.get_pte_pa(1, page, 4).first;
  REQUIRE(vm.available_ppages() == 0);
  CHECK(root == champsim::address{base});
  CHECK(champsim::address{data} >= champsim::address{base + 0x100000});
  CHECK(champsim::address{data} != table);
  CHECK(table >= champsim::address{base + 0x100000});
  CHECK(vm.va_to_pa(0, page).first == data);
  CHECK(vm.get_pte_pa(1, page, 4).first == table);
  CHECK_THROWS_WITH(vm.va_to_pa(1, page), Catch::Matchers::ContainsSubstring("partition exhausted"));
  CHECK_THROWS_WITH(vm.get_pte_pa(2, page, 4), Catch::Matchers::ContainsSubstring("partition exhausted"));
}

TEST_CASE("A synthetic boundary must fit DRAM and leave allocatable pages", "[synthetic-base]")
{
  CHECK_THROWS_AS(make_vmem(base + 1), std::invalid_argument);
  CHECK_THROWS_AS(make_vmem(0xf00000), std::invalid_argument);
  CHECK_THROWS_AS(make_vmem(0x1000000), std::invalid_argument);
  CHECK_THROWS_AS(make_vmem(1ULL << 63), std::invalid_argument);
}

TEST_CASE("The configured PA boundary checks instruction and data addresses before bypasses", "[synthetic-base]")
{
  champsim::runtime_config cfg;
  cfg.set("dram-model=legacy");
  cfg.set("pmem.bank_rows=512");
  cfg.set("vmem.synthetic_base=8388608");
  champsim::static_environment env{cfg};
  auto& core = env.cpu_view().front().get();
  CHECK(env.ptw_view().front().get().CR3_addr == champsim::address{base});
  ooo_model_instr instr{0, input_instr_v2{}};
  instr.is_aarch64 = true;
  SECTION("An instruction fetch can hit the DIB")
  {
    instr.arm_fetch_physical = true;
    instr.arm_fetch_pa = champsim::address{base};
  }
  SECTION("A load can be forwarded by a store")
  {
    instr.arm_memory.append(0x1000, base, 8, true, false);
    instr.arm_memory.loads = 1;
  }
  SECTION("A store can be delayed in the SQ") { instr.arm_memory.append(0x1000, base, 8, true, false); }
  CHECK_THROWS_WITH(core.do_init_instruction(instr), Catch::Matchers::ContainsSubstring("vmem.synthetic_base"));
}
