#include <catch.hpp>

#include "cache.h"
#include "defaults.hpp"
#include "ptw.h"
#include "vmem.h"

namespace
{
using channel = champsim::channel;

channel::request_type request(uint32_t cpu, uint16_t asid, uint64_t address)
{
  channel::request_type pkt;
  pkt.cpu = cpu;
  pkt.asid[0] = static_cast<uint8_t>(asid >> 8);
  pkt.asid[1] = static_cast<uint8_t>(asid);
  pkt.address = pkt.v_address = champsim::address{address};
  return pkt;
}

void tick(champsim::operable& target, int count = 32)
{
  for (int i = 0; i < count; ++i)
    target._operate();
}

void respond(channel& queue, uint64_t data = 0)
{
  REQUIRE_FALSE(queue.RQ.empty());
  queue.RQ.front().data = champsim::address{data};
  queue.returned.emplace_back(queue.RQ.front());
  queue.RQ.pop_front();
}
} // namespace

TEST_CASE("A traced guest PA waits for translation and applies only to its own access", "[trace-pa]")
{
  const auto guest_pa = GENERATE(0ULL, 0x81234000ULL);
  channel core, tlb, lower;
  CACHE l1d{champsim::cache_builder{champsim::defaults::default_l1d}.upper_levels({&core}).lower_translate(&tlb).lower_level(&lower)};
  l1d.initialize();
  auto traced = request(0, 0x1234, 0x1000);
  traced.is_translated = false;
  traced.trace_pa_valid = true;
  traced.trace_pa = champsim::address{guest_pa};
  auto other = request(0, 0x1334, 0x1040);
  other.is_translated = false;
  REQUIRE(core.add_rq(traced));
  REQUIRE(core.add_rq(other));
  tick(l1d);
  REQUIRE(tlb.RQ.size() == 2);
  CHECK(lower.RQ.empty());
  CHECK(tlb.RQ.front().address == traced.v_address);
  CHECK(champsim::same_address_space(tlb.RQ.front(), traced));

  respond(tlb, 0x200000);
  tick(l1d);
  REQUIRE(lower.RQ.size() == 1);
  CHECK(lower.RQ.front().address == traced.trace_pa);
  CHECK(lower.RQ.front().v_address == traced.v_address);
  respond(tlb, 0x300000);
  tick(l1d);
  REQUIRE(lower.RQ.size() == 2);
  CHECK(lower.RQ.back().address == champsim::address{0x300040});
  CHECK(champsim::same_address_space(lower.RQ.back(), other));
}

TEST_CASE("A physical line is shared across CPUs even when the virtual aliases differ", "[trace-pa]")
{
  channel cpu0, cpu1, lower;
  CACHE shared{champsim::cache_builder{champsim::defaults::default_l2c}.upper_levels({&cpu0, &cpu1}).lower_level(&lower)};
  shared.initialize();
  auto first = request(0, 0x1234, 0x4000);
  auto alias = request(1, 0x1235, 0x4010);
  first.v_address = champsim::address{0x1000};
  alias.v_address = champsim::address{0x2010};
  REQUIRE(cpu0.add_rq(first));
  REQUIRE(cpu1.add_rq(alias));
  tick(shared);
  REQUIRE(lower.RQ.size() == 1);
  respond(lower);
  tick(shared);
  CHECK(cpu0.returned.size() == 1);
  CHECK(cpu1.returned.size() == 1);
  REQUIRE(cpu0.add_rq(first));
  tick(shared);
  CHECK(lower.RQ.empty());
  CHECK(cpu0.returned.size() == 2);
}

TEST_CASE("TLB tags, outstanding misses and out-of-order responses distinguish both ASID bytes", "[trace-pa]")
{
  const auto other_asid = GENERATE(0x1334, 0x1235);
  VirtualMemory vmem{champsim::data::bytes{4096}, 4, champsim::chrono::nanoseconds{1}, champsim::data::bytes{1 << 24}};
  channel upper, lower;
  CACHE tlb{champsim::cache_builder{champsim::defaults::default_dtlb}.upper_levels({&upper}).lower_level(&lower).virtual_memory(&vmem)};
  tlb.initialize();
  auto a = request(0, 0x1234, 0x1240);
  auto b = request(0, static_cast<uint16_t>(other_asid), 0x1240);
  REQUIRE(upper.add_rq(a));
  REQUIRE(upper.add_rq(b));
  tick(tlb);
  REQUIRE(lower.RQ.size() == 2);
  std::swap(lower.RQ.front(), lower.RQ.back());
  respond(lower, 0x320000);
  respond(lower, 0x310000);
  tick(tlb);
  REQUIRE(upper.returned.size() == 2);
  upper.returned.clear();
  for (auto pkt : {a, b}) {
    REQUIRE(upper.add_rq(pkt));
    tick(tlb);
    CHECK(lower.RQ.empty());
    REQUIRE(upper.returned.size() == 1);
    CHECK(champsim::same_address_space(upper.returned.front(), pkt));
    CHECK(upper.returned.front().data == (champsim::same_address_space(pkt, a) ? champsim::address{0x310000} : champsim::address{0x320000}));
    upper.returned.clear();
  }
}

TEST_CASE("A page walk and its cached prefixes stay within the originating address space", "[trace-pa]")
{
  const auto fixed = GENERATE(false, true);
  const auto table_size = GENERATE(as<champsim::data::bytes::rep>{}, 2048, 4096);
  VirtualMemory vmem{champsim::data::bytes{table_size}, 4, champsim::chrono::nanoseconds{0}, champsim::data::bytes{1 << 24}};
  channel upper, lower;
  auto builder = champsim::defaults::default_ptw;
  builder.upper_levels({&upper}).lower_level(&lower).virtual_memory(&vmem);
  if (fixed)
    builder.fixed_latency(champsim::chrono::picoseconds{10});
  PageTableWalker walker{builder};
  constexpr uint64_t va = 0x0000'0180'0000'1000;
  for (uint16_t asid : {uint16_t{0x1234}, uint16_t{0x1235}}) {
    auto pkt = request(0, asid, va);
    REQUIRE(upper.add_rq(pkt));
    unsigned steps = 0;
    for (int i = 0; i < 64 && upper.returned.empty(); ++i) {
      walker._operate();
      if (!lower.RQ.empty()) {
        CHECK(champsim::same_address_space(pkt, lower.RQ.front()));
        if (steps == 0)
          CHECK(lower.RQ.front().address == vmem.get_pte_pa(0, champsim::page_number{pkt.address}, 4, asid).first);
        respond(lower);
        ++steps;
      }
    }
    CHECK(steps == (fixed ? 0u : 4u));
    REQUIRE(upper.returned.size() == 1);
    CHECK(champsim::same_address_space(upper.returned.front(), pkt));
    CHECK(upper.returned.front().data == champsim::address{vmem.va_to_pa(0, champsim::page_number{pkt.address}, asid).first});
    upper.returned.clear();
  }
  const champsim::page_number page{champsim::address{va}};
  CHECK(vmem.va_to_pa(0, page, 0x1234).first != vmem.va_to_pa(0, page, 0x1235).first);
  CHECK(vmem.va_to_pa(1, page).first == vmem.va_to_pa(1, page, 0xffff).first);
  CHECK(vmem.va_to_pa(0, page, 0).first != vmem.va_to_pa(0, page, 0xffff).first);
  CHECK(vmem.get_pte_pa(0, page, 4, 0).first != vmem.get_pte_pa(0, page, 4, 0xffff).first);
}

TEST_CASE("A remote invalidation cannot be undone by an outstanding miss or pending fill", "[trace-pa]")
{
  const auto pending_fill = GENERATE(false, true);
  channel core, lower;
  CACHE cache{champsim::cache_builder{champsim::defaults::default_l1d}.upper_levels({&core}).lower_level(&lower).hit_latency(1).fill_latency(6)};
  cache.initialize();
  cache.warmup = false;
  auto pkt = request(0, 0x1234, 0x4320);
  REQUIRE(core.add_rq(pkt));
  tick(cache);
  REQUIRE(lower.RQ.size() == 1);
  if (pending_fill) {
    respond(lower);
    tick(cache, 1);
    REQUIRE(cache.inflight_fills.size() == 1);
  }
  cache.invalidate_entry(champsim::address{0x4300});
  REQUIRE(core.add_rq(pkt));
  if (!pending_fill) {
    tick(cache);
    REQUIRE(lower.RQ.size() == 1);
    respond(lower);
  }
  tick(cache);
  CHECK(core.returned.size() == 1);
  REQUIRE(lower.RQ.size() == 1);
  respond(lower);
  tick(cache);
  CHECK(core.returned.size() == 2);
}
