#include <algorithm>
#include <array>
#include <catch.hpp>
#include <utility>
#include <vector>

#include "cache.h"
#include "coherence.h"
#include "defaults.hpp"
#include "runtime_config.h"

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
  pkt.trace_width = tagged ? 8 : 0;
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

struct coherent_pair {
  static champsim::coherence_config settings()
  {
    champsim::runtime_config cfg;
    cfg.set("coherence.enabled=true");
    cfg.set("coherence.handoff_ns=4");
    cfg.set("coherence.bandwidth_mbps=16000");
    return champsim::coherence_config{cfg, 2};
  }

  champsim::coherence_directory dir{settings()};
  two_cores env;

  coherent_pair()
  {
    for (unsigned i = 0; i < 2; ++i) {
      env.l1[i].connect_coherence(dir, i, champsim::coherence_level::l1d);
      env.l2[i].connect_coherence(dir, i, champsim::coherence_level::l2);
    }
  }
};
} // namespace

TEST_CASE("LLC hit return time delays only timed responses and leaves misses unchanged", "[cache][hit-return]")
{
  auto run = [](bool hit, bool warm, int delay) {
    channel upper, lower;
    CACHE cache{champsim::cache_builder{champsim::defaults::default_llc}.sets(1).ways(1).upper_levels({&upper}).lower_level(&lower)};
    cache.initialize();
    cache.warmup = warm;
    cache.hit_return_latency = cache.clock_period * delay;
    cache.block.front().valid = hit;
    cache.block.front().address = shared_pa;
    cache.block.front().data = champsim::address{0xdead};
    auto pkt = access_packet(0, access_type::LOAD);
    pkt.is_translated = true;
    REQUIRE(upper.add_rq(pkt));
    int cycle = 0;
    while (cycle < 100 && upper.returned.empty()) {
      cache._operate();
      ++cycle;
      while (!lower.RQ.empty()) {
        REQUIRE_FALSE(hit);
        lower.returned.emplace_back(lower.RQ.front());
        lower.RQ.pop_front();
      }
    }
    REQUIRE(upper.returned.size() == 1);
    if (hit)
      CHECK(upper.returned.front().data == champsim::address{0xdead});
    return cycle;
  };
  CHECK(run(true, false, 17) == run(true, false, 0) + 17);
  CHECK(run(true, true, 17) == run(true, true, 0));
  CHECK(run(false, false, 17) == run(false, false, 0));
}

TEST_CASE_METHOD(coherent_pair, "Warmup retention is deterministic across copies and preserves dirty lines", "[cache][warmup]")
{
  auto& first = env.l1[0];
  auto& second = env.l1[1];
  REQUIRE_THROWS_AS(first.retain_warmup_lines(101), std::invalid_argument);
  REQUIRE(first.block.size() >= 128);
  for (std::size_t i = 0; i < 128; ++i) {
    first.block[i].address = champsim::address{(i + 1) * 128};
    first.block[i].valid = true;
    second.block[127 - i].address = champsim::address{(i + 1) * 128 + 8};
    second.block[127 - i].valid = true;
  }
  first.retain_warmup_lines(100);
  CHECK(std::count_if(first.block.begin(), first.block.end(), [](const auto& line) { return line.valid; }) == 128);
  first.retain_warmup_lines(50);
  second.retain_warmup_lines(50);
  const auto kept = std::count_if(first.block.begin(), first.block.end(), [](const auto& line) { return line.valid; });
  CHECK(kept > 0);
  CHECK(kept < 128);
  for (std::size_t i = 0; i < 128; ++i)
    CHECK(first.block[i].valid == second.block[127 - i].valid);
  first.block[0].valid = first.block[0].dirty = true;
  first.retain_warmup_lines(0);
  CHECK(first.block[0].valid);
  CHECK(first.block[0].dirty);
  CHECK(std::none_of(first.block.begin() + 1, first.block.end(), [](const auto& line) { return line.valid; }));
}

TEST_CASE_METHOD(coherent_pair, "Warmup residency can retain a recent working set per requesting core", "[cache][warmup]")
{
  auto& cache = env.l1[0];
  REQUIRE_THROWS_AS(cache.retain_warmup_lines(100, 100, {0, 101}), std::invalid_argument);
  REQUIRE(cache.block.size() >= 12);
  for (std::size_t i = 0; i < 12; ++i) {
    auto& line = cache.block[i];
    line.address = champsim::address{(12 - i) * 64};
    line.valid = true;
    line.cpu = static_cast<uint32_t>(i % 2);
    line.warmup_touch = i + 1;
  }
  cache.block[0].dirty = true;
  cache.block[1].page_table = true;
  cache.block[2].page_table = true;
  cache.block[3].cpu = 2;
  SECTION("each stream has its own quota and unlisted CPUs use the fallback")
  {
    cache.retain_warmup_lines(100, 100, {50, 25}, true);
    for (std::size_t i = 0; i < 12; ++i)
      CHECK(cache.block[i].valid == (i < 4 || i == 8 || i >= 10));
  }
  SECTION("extreme quotas do not discard dirty data")
  {
    cache.retain_warmup_lines(0, 0, {0, 100});
    for (std::size_t i = 0; i < 12; ++i)
      CHECK(cache.block[i].valid == (i == 0 || (i >= 5 && i % 2 == 1)));
  }
}

TEST_CASE("LLC occupancy starts after warmup filtering and tracks the final core completion", "[cache][warmup]")
{
  channel upper, lower;
  CACHE llc{champsim::cache_builder{champsim::defaults::default_llc}.sets(2).ways(2).upper_levels({&upper}).lower_level(&lower)};
  llc.initialize();
  REQUIRE(llc.block.size() == 4);
  llc.begin_phase();
  CHECK(llc.sim_stats.capacity_lines == 4);
  CHECK(llc.sim_stats.start_occupancy.valid_lines == 0);
  for (std::size_t i = 0; i < 4; ++i) {
    llc.block[i].valid = true;
    llc.block[i].address = champsim::address{(i + 1) * 128};
  }
  llc.block[0].dirty = llc.block[0].page_table = true;
  llc.block[1].page_table = true;
  llc.end_phase(0);
  CHECK(llc.roi_stats.end_occupancy.valid_lines == 4);

  llc.retain_warmup_lines(0, 100);
  llc.warmup = false;
  llc.begin_phase();
  CHECK(llc.roi_stats.capacity_lines == 4);
  CHECK(llc.sim_stats.start_occupancy.valid_lines == 2);
  CHECK(llc.sim_stats.start_occupancy.dirty_lines == 1);
  CHECK(llc.sim_stats.start_occupancy.pte_lines == 2);
  llc.block[2].valid = true;
  llc.end_phase(0);
  const auto earlier = llc.roi_stats;
  CHECK(earlier.end_occupancy.valid_lines == 3);

  // An invalidated slot may still have dirty and page-table metadata.
  llc.block[0].valid = false;
  llc.end_phase(1);
  CHECK(llc.roi_stats.start_occupancy.valid_lines == 2);
  CHECK(llc.roi_stats.end_occupancy.valid_lines == 2);
  CHECK(llc.roi_stats.end_occupancy.dirty_lines == 0);
  CHECK(llc.roi_stats.end_occupancy.pte_lines == 1);
  const auto interval = llc.sim_stats - earlier;
  CHECK(interval.capacity_lines == 4);
  CHECK(interval.start_occupancy.valid_lines == 3);
  CHECK(interval.end_occupancy.valid_lines == 2);
}

TEST_CASE("Timed LLC pressure only evicts clean resident lines and creates no traffic", "[cache][background]")
{
  two_cores env;
  auto& llc = env.llc;
  auto& slot = llc.block.front();
  slot.valid = true;
  slot.prefetch = true;
  slot.address = shared_pa;
  env.l1[0].block.front() = slot;
  llc.begin_phase();
  llc._operate();
  CHECK(slot.valid);
  CHECK(llc.sim_stats.background_attempts == 0);

  llc.background_interval_cycles = 2;
  llc.warmup = true;
  llc._operate();
  llc._operate();
  CHECK(llc.sim_stats.background_attempts == 0);
  llc.warmup = false;
  llc.begin_phase();
  llc._operate();
  CHECK(slot.valid);
  llc._operate();
  CHECK_FALSE(slot.valid);
  CHECK(line_present(env.l1[0]));
  CHECK(llc.sim_stats.pf_useless == 1);
  llc.end_phase(0);
  CHECK(llc.roi_stats.background_attempts == 1);
  CHECK(llc.roi_stats.background_evictions == 1);
  CHECK(llc.roi_stats.start_occupancy.valid_lines == 1);
  CHECK(llc.roi_stats.end_occupancy.valid_lines == 0);

  llc._operate();
  llc._operate();
  slot.valid = true;
  slot.dirty = true;
  llc._operate();
  llc._operate();
  CHECK(line_present(llc, true));
  const auto delta = llc.sim_stats - llc.roi_stats;
  CHECK(delta.background_attempts == 2);
  CHECK(delta.background_evictions == 0);
  CHECK(env.memory.RQ.empty());
  CHECK(env.memory.WQ.empty());
  CHECK(env.memory.PQ.empty());

  llc._operate();
  llc.begin_phase();
  llc._operate();
  CHECK(llc.sim_stats.background_attempts == 0);
  CHECK(llc.sim_stats.start_occupancy.valid_lines == 1);
  CHECK(llc.sim_stats.start_occupancy.dirty_lines == 1);
}

TEST_CASE("LLC pressure is reproducible and keeps its interval across cache moves", "[cache][background]")
{
  auto pattern = [](uint64_t seed) {
    channel upper, lower;
    const auto make_cache = [&]() {
      return CACHE{champsim::cache_builder{champsim::defaults::default_llc}.sets(64).ways(2).upper_levels({&upper}).lower_level(&lower)};
    };
    auto first = make_cache();
    first.initialize();
    first.warmup = false;
    first.background_seed = seed;
    first.background_interval_cycles = 3;
    first.begin_phase();
    for (auto& line : first.block)
      line.valid = true;
    first._operate();
    CACHE second{std::move(first)};
    second._operate();
    auto last = make_cache();
    last = std::move(second);
    last._operate();
    CHECK(last.sim_stats.background_attempts == 1);
    CHECK(last.sim_stats.background_evictions == 1);
    for (int cycle = 0; cycle < 48; ++cycle)
      last._operate();
    CHECK(last.sim_stats.background_attempts == 17);
    std::vector<bool> valid;
    for (const auto& line : last.block)
      valid.push_back(line.valid);
    return valid;
  };
  const auto initial = pattern(5);
  CHECK(initial == pattern(5));
  CHECK(initial != pattern(6));
}

TEST_CASE("Warmup contention retains recent lines independently in each set", "[cache][warmup]")
{
  channel up, down;
  CACHE llc{champsim::cache_builder{champsim::defaults::default_llc}.name("LLC").sets(2).ways(4).upper_levels({&up}).lower_level(&down)};
  for (std::size_t i = 0; i < 8; ++i) {
    auto& line = llc.block[i];
    line.valid = true;
    line.address = champsim::address{(2 * (i % 4 + 1) + i / 4) * 64};
    line.warmup_touch = i + 1;
  }
  champsim::simulation_knobs knobs;
  knobs.warmup_retention_pct = 50;
  SECTION("a hotter set cannot take all the ways")
  {
    CACHE::retain_warmup_by_set({llc}, knobs);
    for (std::size_t i = 0; i < 8; ++i)
      CHECK(llc.block[i].valid == (i % 4 >= 2));
  }
  SECTION("the LLC fill determines the stream, but a private hit refreshes the block")
  {
    two_cores pair;
    auto& first = pair.l1[0].block[0];
    first = llc.block[0];
    first.warmup_touch = 20;
    auto& second = pair.l1[1].block[0];
    second = first;
    second.cpu = 1;
    auto& stale = pair.l2[0].block[0];
    stale = llc.block[1];
    llc.block[2].cpu = llc.block[3].cpu = 1;
    knobs.warmup_data_by_cpu = {50, 0};
    CACHE::retain_warmup_by_set({pair.l1[1], pair.l2[0], llc, pair.l1[0]}, knobs);
    CHECK(first.valid);
    CHECK(second.valid);
    CHECK(llc.block[0].valid);
    CHECK_FALSE(stale.valid);
    CHECK_FALSE(llc.block[1].valid);
    CHECK_FALSE(llc.block[2].valid);
    CHECK_FALSE(llc.block[3].valid);
  }
  SECTION("a dirty copy protects the entire block and private-only lines remain eligible")
  {
    two_cores pair;
    auto& private_lines = pair.l1[0].block;
    private_lines[0] = llc.block[0];
    private_lines[0].dirty = true;
    private_lines[1] = llc.block[1];
    private_lines[1].page_table = true;
    private_lines[2].valid = true;
    private_lines[2].address = champsim::address{0x8000};
    knobs.warmup_retention_pct = 0;
    CACHE::retain_warmup_by_set({llc, pair.l1[0]}, knobs);
    CHECK(private_lines[0].valid);
    CHECK(llc.block[0].valid);
    CHECK(private_lines[1].valid);
    CHECK(llc.block[1].valid);
    CHECK_FALSE(private_lines[2].valid);
    knobs.warmup_pte_retention_pct = 0;
    CACHE::retain_warmup_by_set({llc, pair.l1[0]}, knobs);
    CHECK_FALSE(private_lines[1].valid);
    CHECK_FALSE(llc.block[1].valid);
    CHECK(private_lines[0].dirty);
  }
}

TEST_CASE("Fractional warmup ways are repeatable and seed-sensitive in sparse sets", "[cache][warmup]")
{
  auto pattern = [](uint64_t seed) {
    channel up, down;
    CACHE cache{champsim::cache_builder{champsim::defaults::default_llc}.sets(128).ways(1).upper_levels({&up}).lower_level(&down)};
    for (std::size_t i = 0; i < cache.block.size(); ++i) {
      cache.block[i].valid = true;
      cache.block[i].address = champsim::address{(i + 128) * 64};
    }
    champsim::simulation_knobs knobs;
    knobs.warmup_seed = seed;
    knobs.warmup_retention_pct = 101;
    REQUIRE_THROWS_AS(CACHE::retain_warmup_by_set({cache}, knobs), std::invalid_argument);
    knobs.warmup_retention_pct = 50;
    CACHE::retain_warmup_by_set({cache}, knobs);
    std::vector<bool> result;
    for (const auto& line : cache.block)
      result.push_back(line.valid);
    return result;
  };
  const auto first = pattern(24);
  CHECK(first == pattern(24));
  CHECK(first != pattern(25));
  CHECK(std::count(first.begin(), first.end(), true) > 0);
  CHECK(std::count(first.begin(), first.end(), false) > 0);
}

TEST_CASE_METHOD(coherent_pair, "Warmup can retain page table lines separately from ordinary data", "[cache][warmup]")
{
  auto& cache = env.l1[0];
  REQUIRE_THROWS_AS(cache.retain_warmup_lines(100, 101), std::invalid_argument);
  env.issue(access_packet(0, access_type::LOAD));
  auto translation = access_packet(0, access_type::TRANSLATION, false, champsim::address{0x6880});
  translation.response_requested = true;
  env.issue(translation);
  const auto has_pte = [](const CACHE& c) {
    return std::any_of(c.block.begin(), c.block.end(), [](const auto& line) { return line.valid && line.page_table; });
  };
  REQUIRE(has_pte(cache));
  REQUIRE(has_pte(env.l2[0]));
  cache.retain_warmup_lines(0, 100);
  CHECK_FALSE(line_present(cache));
  CHECK(has_pte(cache));
  env.l2[0].retain_warmup_lines(100, 0);
  CHECK(line_present(env.l2[0]));
  CHECK_FALSE(has_pte(env.l2[0]));
  cache.retain_warmup_lines(0);
  CHECK_FALSE(has_pte(cache));
}

TEST_CASE_METHOD(coherent_pair, "Discarded warmup copies no longer require invalidation", "[coherence][warmup]")
{
  env.issue(access_packet(0, access_type::LOAD));
  REQUIRE(line_present(env.l1[0]));
  SECTION("physical hash")
  {
    for (auto* cache : env.caches)
      cache->retain_warmup_lines(0);
  }
  SECTION("set contention")
  {
    champsim::simulation_knobs knobs;
    knobs.warmup_retention_pct = 0;
    CACHE::retain_warmup_by_set({env.llc, env.l1[0], env.l2[0], env.l1[1], env.l2[1]}, knobs);
  }
  REQUIRE_FALSE(line_present(env.l1[0]));
  dir.reset_stats();
  env.issue(access_packet(1, access_type::WRITE));
  CHECK(dir.statistics().invalidations == 0);
  CHECK(dir.statistics().transfers == 0);
}

TEST_CASE_METHOD(coherent_pair, "A read of a peer's written line transfers data without querying the reader's L2", "[coherence][trace-sharing]")
{
  env.issue(access_packet(0, access_type::WRITE));
  REQUIRE(line_present(env.l1[0]));
  dir.reset_stats();
  REQUIRE(env.core[1].add_rq(access_packet(1, access_type::LOAD)));
  for (int i = 0; i < 8; ++i)
    env.l1[1]._operate();
  CHECK(env.core[1].returned.empty()); // Two ns cannot complete the four-ns handoff.
  env.drain();
  REQUIRE(env.core[1].returned.size() == 1);
  CHECK(line_present(env.l1[1]));
  CHECK(env.to_l2[1].sim_stats.RQ_TO_CACHE == 0);
  const auto stats = dir.statistics();
  CHECK(stats.read_requests == 1);
  CHECK(stats.transfers == 1);
  CHECK(stats.data_bytes == BLOCK_SIZE);
  CHECK(stats.service_ps == 8500); // 4 ns plus an 8 B request and a 64 B reply at 16 GB/s.

  // The two eight-byte stores use disjoint bytes of one physical line.
  env.issue(access_packet(1, access_type::WRITE, true, champsim::address{0x4248}));
  CHECK(dir.statistics().false_sharing_candidates == 1);
}

TEST_CASE_METHOD(coherent_pair, "An unrelated L1 hit can pass a pending handoff with one tag port", "[coherence][trace-sharing]")
{
  const champsim::address other{0x4440};
  env.issue(access_packet(0, access_type::WRITE));
  env.issue(access_packet(1, access_type::LOAD, true, other));
  env.core[1].returned.clear();
  env.l1[1].MAX_TAG = champsim::bandwidth::maximum_type{1};
  REQUIRE(env.core[1].add_rq(access_packet(1, access_type::LOAD)));
  REQUIRE(env.core[1].add_rq(access_packet(1, access_type::LOAD, true, other)));
  env.drain();
  REQUIRE(env.core[1].returned.size() == 2);
  CHECK(env.core[1].returned.front().address == other);
  CHECK(env.core[1].returned.back().address == shared_pa);
}

TEST_CASE_METHOD(coherent_pair, "A shared write upgrade waits for one invalidation ACK even on repeated queue stalls", "[coherence][trace-sharing]")
{
  const auto blocked = GENERATE(false, true);
  env.issue(access_packet(0, access_type::LOAD));
  env.issue(access_packet(1, access_type::LOAD));
  REQUIRE(line_present(env.l1[0]));
  REQUIRE(line_present(env.l1[1]));
  dir.reset_stats();

  if (blocked) {
    // Keep the one-entry write queue occupied past the handoff latency.
    REQUIRE(env.to_l2[0].add_wq(access_packet(0, access_type::WRITE, false)));
    REQUIRE(env.core[0].add_wq(access_packet(0, access_type::WRITE)));
    for (int i = 0; i < 96; ++i)
      env.l1[0]._operate();
    REQUIRE(env.to_l2[0].sim_stats.WQ_FULL > 0);
    env.to_l2[0].WQ.pop_front();
    env.drain();
  } else {
    env.issue(access_packet(0, access_type::WRITE));
  }
  CHECK_FALSE(line_present(env.l1[1]));
  CHECK_FALSE(line_present(env.l2[1]));
  CHECK(env.to_llc[0].sim_stats.WQ_TO_CACHE == 1);
  const auto stats = dir.statistics();
  CHECK(stats.upgrades == 1);
  CHECK(stats.invalidations == 1);
  CHECK(stats.acknowledgements == 1);
  CHECK(stats.control_bytes == 16);
  CHECK(stats.service_ps == 5000); // The retry never charges a second request or ACK.
}

TEST_CASE_METHOD(coherent_pair, "Untagged accesses bypass coherence and warmup does not charge a handoff", "[coherence][trace-sharing]")
{
  const auto warm = GENERATE(false, true);
  for (auto* cache : env.caches)
    cache->warmup = warm;
  env.issue(access_packet(0, access_type::WRITE, warm));
  env.issue(access_packet(1, access_type::LOAD, warm));
  CHECK(env.core[1].returned.size() == 1);
  const auto stats = dir.statistics();
  CHECK(stats.service_ps == 0);
  CHECK(stats.queue_delay_ps == 0);
  CHECK(stats.line_wait_ps == 0);
  if (!warm) {
    CHECK(stats.read_requests == 0);
    CHECK(stats.exclusive_requests == 0);
    CHECK(stats.transfers == 0);
    CHECK(line_present(env.l1[0], true));
  }
}

TEST_CASE_METHOD(coherent_pair, "Cold reads and writes from different cores retire the same line in either order", "[coherence][trace-sharing]")
{
  const auto writer = GENERATE(0u, 1u);
  const auto reader = 1u - writer;
  REQUIRE(env.core[writer].add_wq(access_packet(writer, access_type::WRITE)));
  REQUIRE(env.core[reader].add_rq(access_packet(reader, access_type::LOAD)));
  env.drain();
  REQUIRE(env.core[reader].returned.size() == 1);
  REQUIRE(env.to_llc[writer].sim_stats.WQ_TO_CACHE == 1);
  CHECK(dir.statistics().exclusive_requests == 1);
  CHECK(dir.statistics().read_requests == 1);
  // A stuck ticket can survive the first reply and starve a later access.
  env.issue(access_packet(reader, access_type::LOAD));
  CHECK(env.core[reader].returned.size() == 2);
}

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
