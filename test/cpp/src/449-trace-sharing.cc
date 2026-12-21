#include <algorithm>
#include <array>
#include <catch.hpp>

#include "cache.h"
#include "defaults.hpp"

namespace
{
using channel = champsim::channel;
constexpr champsim::address shared_pa{0x4240};

auto access_packet(unsigned cpu, access_type type, bool tagged = true, champsim::address pa = shared_pa)
{
  channel::request_type pkt;
  pkt.cpu = cpu;
  pkt.type = type;
  pkt.response_requested = type == access_type::LOAD;
  pkt.address = pkt.trace_pa = pa;
  pkt.trace_pa_valid = tagged;
  pkt.v_address = champsim::address{0x1240 + cpu * 0x1000};
  pkt.asid[0] = static_cast<uint8_t>(cpu);
  return pkt;
}

auto line_present(const CACHE& cache, bool dirty = false)
{
  return std::any_of(cache.block.begin(), cache.block.end(), [dirty](const auto& line) {
    return line.valid && line.dirty == dirty && champsim::block_number{line.address} == champsim::block_number{shared_pa};
  });
}

struct two_cores {
  std::array<channel, 2> core, to_llc;
  std::array<channel, 2> to_l2{channel{16, 16, 1, champsim::data::bits{6}, false}, channel{16, 16, 1, champsim::data::bits{6}, false}};
  channel memory;

  CACHE private_l1(unsigned i)
  {
    return CACHE{champsim::cache_builder{champsim::defaults::default_l1d}.upper_levels({&core[i]}).lower_level(&to_l2[i])};
  }
  CACHE private_l2(unsigned i)
  {
    return CACHE{champsim::cache_builder{champsim::defaults::default_l2c}.upper_levels({&to_l2[i]}).lower_level(&to_llc[i])};
  }
  std::array<CACHE, 2> l1{private_l1(0), private_l1(1)};
  std::array<CACHE, 2> l2{private_l2(0), private_l2(1)};
  CACHE llc{champsim::cache_builder{champsim::defaults::default_llc}.sets(1).ways(1).upper_levels({&to_llc[0], &to_llc[1]}).lower_level(&memory)};
  std::array<CACHE*, 5> caches{&llc, &l1[0], &l2[0], &l1[1], &l2[1]};

  explicit two_cores(bool connect = true)
  {
    if (connect) {
      l1[0].add_trace_peer(l1[1], l2[1]);
      l1[1].add_trace_peer(l1[0], l2[0]);
    }
    for (auto* cache : caches) {
      cache->initialize();
      cache->warmup = false;
    }
  }

  void drain()
  {
    for (int i = 0; i < 200; ++i) {
      for (auto* cache : caches)
        cache->_operate();
      while (!memory.RQ.empty()) {
        memory.returned.emplace_back(memory.RQ.front());
        memory.RQ.pop_front();
      }
    }
  }
  void issue(channel::request_type pkt)
  {
    auto& queue = core.at(pkt.cpu);
    REQUIRE((pkt.type == access_type::WRITE ? queue.add_wq(pkt) : queue.add_rq(pkt)));
    drain();
  }
};
} // namespace

TEST_CASE_METHOD(two_cores, "A traced store invalidates remote private copies on both a miss and a hit", "[trace-sharing]")
{
  issue(access_packet(1, access_type::LOAD));
  REQUIRE(line_present(l1[1]));
  REQUIRE(line_present(l2[1]));
  for (unsigned writes = 1; writes <= 2; ++writes) {
    issue(access_packet(0, access_type::WRITE));
    CHECK(line_present(l1[0]));
    CHECK_FALSE(line_present(l1[1]));
    CHECK_FALSE(line_present(l2[1]));
    CHECK(line_present(llc, true));
    CHECK(to_l2[0].sim_stats.WQ_TO_CACHE == writes);
    CHECK(to_llc[0].sim_stats.WQ_TO_CACHE == writes);
    CHECK(to_l2[0].sim_stats.RQ_TO_CACHE == 1);
    issue(access_packet(1, access_type::LOAD));
    CHECK(to_llc[1].sim_stats.RQ_TO_CACHE == writes + 1);
    CHECK(core[1].returned.size() == writes + 1);
    CHECK(memory.sim_stats.RQ_TO_CACHE == 1);
  }
  issue(access_packet(0, access_type::LOAD, true, champsim::address{0x8240}));
  REQUIRE(memory.WQ.size() == 1);
  CHECK(memory.WQ.front().address == shared_pa);
}

TEST_CASE("Unconnected and untagged stores retain the private write-back policy", "[trace-sharing]")
{
  const auto connected = GENERATE(false, true);
  two_cores env{connected};
  env.issue(access_packet(1, access_type::LOAD));
  env.issue(access_packet(0, access_type::WRITE, !connected));
  CHECK(line_present(env.l1[0], true));
  CHECK(line_present(env.l1[1]));
  CHECK(line_present(env.l2[1]));
  CHECK(env.to_l2[0].sim_stats.WQ_TO_CACHE == 0);
  CHECK(env.to_llc[0].sim_stats.WQ_TO_CACHE == 0);
}

TEST_CASE_METHOD(two_cores, "A blocked traced store drains a dirty peer once and retries without losing the write", "[trace-sharing]")
{
  issue(access_packet(0, access_type::LOAD));
  issue(access_packet(1, access_type::WRITE, false));
  REQUIRE(line_present(l1[1], true));
  // Hold the writer's one-entry L2 write queue full while retrying its L1D hit.
  REQUIRE(to_l2[0].add_wq(access_packet(0, access_type::WRITE, false)));
  REQUIRE(core[0].add_wq(access_packet(0, access_type::WRITE)));
  for (int i = 0; i < 32; ++i)
    l1[0]._operate();
  CHECK(line_present(l1[1]));
  CHECK(to_l2[1].sim_stats.WQ_TO_CACHE == 1);
  CHECK(to_l2[0].sim_stats.WQ_FULL > 0);
  to_l2[0].WQ.pop_front();
  drain();
  CHECK_FALSE(line_present(l1[1]));
  CHECK_FALSE(line_present(l2[1]));
  CHECK(to_llc[0].sim_stats.WQ_TO_CACHE == 1);
  CHECK(to_llc[1].sim_stats.WQ_TO_CACHE == 1);
  CHECK(line_present(llc, true));
}

TEST_CASE("A fallback load retains its VA and ASID when a traced alias requests the same physical line", "[trace-sharing]")
{
  const auto tagged_first = GENERATE(false, true);
  channel core, lower;
  CACHE l1d{champsim::cache_builder{champsim::defaults::default_l1d}.upper_levels({&core}).lower_level(&lower)};
  l1d.initialize();
  const auto tagged = access_packet(0, access_type::LOAD);
  auto fallback = access_packet(0, access_type::LOAD, false);
  fallback.v_address = champsim::address{0xf240};
  fallback.asid[1] = 7;
  REQUIRE(core.add_rq(tagged_first ? tagged : fallback));
  REQUIRE(core.add_rq(tagged_first ? fallback : tagged));
  for (int i = 0; i < 32; ++i)
    l1d._operate();
  REQUIRE(lower.RQ.size() == 1);
  lower.returned.emplace_back(lower.RQ.front());
  lower.RQ.pop_front();
  for (int i = 0; i < 32; ++i)
    l1d._operate();
  CHECK(lower.RQ.empty());
  REQUIRE(core.returned.size() == 2);
  CHECK(std::any_of(core.returned.begin(), core.returned.end(), [&](const auto& pkt) {
    return pkt.v_address == fallback.v_address && champsim::same_address_space(pkt, fallback);
  }));
}

TEST_CASE("A simultaneous read and writeback install one dirty line in either order", "[trace-sharing]")
{
  const auto read_first = GENERATE(false, true);
  const auto tagged_write = GENERATE(false, true);
  channel upper, memory;
  CACHE llc{champsim::cache_builder{champsim::defaults::default_llc}
                .sets(1)
                .ways(2)
                .upper_levels({&upper})
                .lower_level(&memory)
                .hit_latency(1)
                .fill_latency(8)};
  llc.initialize();
  llc.track_writeback_cpu = true;
  llc.warmup = false;
  auto read = access_packet(0, access_type::LOAD, false);
  auto write = access_packet(1, access_type::WRITE, tagged_write);
  if (read_first) {
    REQUIRE(upper.add_rq(read));
    for (int i = 0; i < 32; ++i)
      llc._operate();
    REQUIRE(memory.RQ.size() == 1);
    REQUIRE(upper.add_wq(write));
    for (int i = 0; i < 32; ++i)
      llc._operate();
    memory.returned.emplace_back(memory.RQ.front());
    memory.RQ.pop_front();
  } else {
    REQUIRE(upper.add_wq(write));
    for (int i = 0; i < 32 && llc.inflight_fills.empty(); ++i)
      llc._operate();
    REQUIRE(llc.inflight_fills.size() == 1);
    REQUIRE(upper.add_rq(read));
  }
  for (int i = 0; i < 32; ++i)
    llc._operate();
  CHECK(memory.RQ.empty());
  CHECK(upper.returned.size() == 1);
  CHECK(std::count_if(llc.block.begin(), llc.block.end(), [](const auto& line) { return line.valid; }) == 1);
  CHECK(line_present(llc, true));
  const auto dirty = std::find_if(llc.block.begin(), llc.block.end(), [](const auto& b) { return b.valid && b.dirty; });
  REQUIRE(dirty != llc.block.end());
  CHECK(dirty->cpu == 1);
}

TEST_CASE("A NUMA LLC attributes dirty eviction to the last writer, not the replacing core", "[numa][trace-sharing]")
{
  channel upper, memory;
  CACHE llc{champsim::cache_builder{champsim::defaults::default_llc}.sets(1).ways(1).upper_levels({&upper}).lower_level(&memory).hit_latency(1).fill_latency(1)};
  llc.initialize();
  llc.track_writeback_cpu = true;
  llc.warmup = false;
  for (const auto cpu : {0u, 1u}) {
    REQUIRE(upper.add_wq(access_packet(cpu, access_type::WRITE, false)));
    for (int i = 0; i < 16; ++i)
      llc._operate();
    REQUIRE(memory.WQ.empty());
  }
  REQUIRE(upper.add_wq(access_packet(0, access_type::WRITE, false, champsim::address{0x8180})));
  for (int i = 0; i < 16; ++i)
    llc._operate();
  REQUIRE(memory.WQ.size() == 1);
  CHECK(memory.WQ.front().cpu == 1);
  CHECK(memory.WQ.front().address == shared_pa);
}
