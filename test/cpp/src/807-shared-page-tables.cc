#include <catch.hpp>

#include "defaults.hpp"
#include "static_environment.h"
#include "vmem.h"

namespace
{
using bytes = champsim::data::bytes;
constexpr uint64_t boundary = 0x800000;

VirtualMemory make_memory(bool share, uint64_t base = boundary)
{
  return VirtualMemory{bytes{PAGE_SIZE}, 4, champsim::chrono::nanoseconds{10}, bytes{0x1000000}, std::nullopt, base, share};
}
} // namespace

TEST_CASE("Only trace-backed pages of the same ASID can share page table frames", "[vmem][shared-page-tables]")
{
  const bool enabled = GENERATE(false, true);
  auto vm = make_memory(enabled);
  const champsim::address va{PAGE_SIZE * 3 + 16}, pa{PAGE_SIZE * 5 + 16};
  const champsim::page_number vpn{va};
  vm.observe_trace_mapping(0, 7, va, pa);
  vm.observe_trace_mapping(1, 7, va + 8, pa + 8);
  vm.observe_trace_mapping(1, 8, va, pa + PAGE_SIZE);
  for (std::size_t level = 1; level <= vm.pt_levels; ++level) {
    const auto a = vm.get_pte_pa(0, vpn, level, 7).first;
    const auto b = vm.get_pte_pa(1, vpn, level, 7);
    CHECK((a == b.first) == enabled);
    CHECK((b.second == champsim::chrono::clock::duration::zero()) == enabled);
    CHECK(vm.get_pte_pa(1, vpn, level, 8).first != a);
    CHECK(vm.get_pte_pa(2, vpn, level, 7).first != a);
  }
  // PTE timing can be shared without changing fallback physical addresses.
  CHECK(vm.va_to_pa(0, vpn, 7).first != vm.va_to_pa(1, vpn, 7).first);
  const champsim::page_number adjacent{va + PAGE_SIZE};
  CHECK(vm.get_pte_pa(0, adjacent, 1, 7).first != vm.get_pte_pa(1, adjacent, 1, 7).first);
}

TEST_CASE("Shared page tables reject inconsistent guest page identities", "[vmem][shared-page-tables]")
{
  CHECK_THROWS_AS(make_memory(true, 0), std::invalid_argument);
  auto vm = make_memory(true);
  const champsim::address va{PAGE_SIZE}, pa{2 * PAGE_SIZE};
  vm.observe_trace_mapping(0, 3, va, pa);
  CHECK_THROWS_WITH(vm.observe_trace_mapping(1, 3, va, pa + PAGE_SIZE), Catch::Matchers::ContainsSubstring("conflicting guest PA"));
  CHECK_THROWS_WITH(vm.observe_trace_mapping(0, 3, va, pa + 1), Catch::Matchers::ContainsSubstring("offset"));
  CHECK_FALSE(vm.shares_page_table(1, 3, champsim::page_number{va}));
  CHECK_NOTHROW(vm.observe_trace_mapping(1, 4, va, pa + PAGE_SIZE));
}

TEST_CASE("The page walker shares PTE lines but preserves request origin and private walk caches", "[ptw][shared-page-tables]")
{
  auto vm = make_memory(true);
  champsim::channel upper, lower;
  PageTableWalker walker{champsim::ptw_builder{champsim::defaults::default_ptw}.upper_levels({&upper}).lower_level(&lower).virtual_memory(&vm)};
  walker.warmup = false;
  walker.begin_phase();
  const champsim::address va{3 * PAGE_SIZE}, pa{5 * PAGE_SIZE};
  auto walk = [&](uint32_t cpu, champsim::address target, std::size_t reads) {
    champsim::channel::request_type req;
    req.address = req.v_address = target;
    req.cpu = cpu;
    req.asid[0] = 0;
    req.asid[1] = 7;
    REQUIRE(upper.add_rq(req));
    std::size_t remaining = reads;
    for (int i = 0; i < 512 && upper.returned.empty(); ++i) {
      walker._operate();
      for (const auto& packet : lower.RQ) {
        REQUIRE(remaining > 0);
        CHECK(packet.cpu == cpu);
        CHECK(packet.address == vm.get_pte_pa(cpu, champsim::page_number{target}, remaining, 7).first);
        lower.returned.emplace_back(packet);
        --remaining;
      }
      lower.RQ.clear();
    }
    REQUIRE(upper.returned.size() == 1);
    CHECK(upper.returned.front().cpu == cpu);
    CHECK(remaining == 0);
    upper.returned.clear();
  };
  vm.observe_trace_mapping(0, 7, va, pa);
  vm.observe_trace_mapping(1, 7, va, pa);
  walk(0, va, 4);
  walk(1, va, 4);
  walk(1, va, 1);
  walk(1, va + PAGE_SIZE, 4); // Same prefix, but the adjacent page has no traced PA.
}

TEST_CASE("Core observes explicit-ASID RAM before DIB and forwarding bypasses", "[vmem][shared-page-tables]")
{
  champsim::runtime_config cfg;
  cfg.set("dram-model=legacy");
  cfg.set("pmem.bank_rows=512");
  cfg.set("vmem.synthetic_base=8388608");
  cfg.set("vmem.shared_page_tables=true");
  champsim::static_environment env{cfg};
  auto& core = env.cpu_view().front().get();
  REQUIRE(core.trace_vmem != nullptr);
  ooo_model_instr instr{0, input_instr_v2{}};
  instr.is_aarch64 = instr.explicit_asid = true;
  instr.asid = {1, 2};
  instr.ip = champsim::address{PAGE_SIZE};
  instr.arm_fetch_physical = true;
  instr.arm_fetch_pa = champsim::address{2 * PAGE_SIZE};
  instr.arm_memory.append(PAGE_SIZE, 3 * PAGE_SIZE, 8, true, false);
  SECTION("A single ASID cannot map a fetch and a load to different frames")
  {
    CHECK_THROWS_WITH(core.do_init_instruction(instr), Catch::Matchers::ContainsSubstring("conflicting guest PA"));
    CHECK(core.trace_vmem->shares_page_table(0, 0x102, champsim::page_number{instr.ip}));
  }
  SECTION("An implicit ASID never opts into sharing")
  {
    instr.explicit_asid = false;
    CHECK_NOTHROW(core.do_init_instruction(instr));
    CHECK_FALSE(core.trace_vmem->shares_page_table(0, 0xffff, champsim::page_number{instr.ip}));
  }
}
