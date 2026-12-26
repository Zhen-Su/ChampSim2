#include <catch.hpp>

#include "channel.h"
#include "defs.h"
#include "numa_memory.h"
#include "operable.h"
#include "ramulator2_memory_backend.h"
#include "ramulator2_test_driver.hpp"
#include "runtime_config.h"

namespace
{
using channel = champsim::channel;
constexpr auto page = champsim::defs::page_size;

channel::request_type packet(uint32_t cpu, uint64_t pa, access_type type = access_type::LOAD)
{
  channel::request_type p;
  p.cpu = cpu;
  p.address = champsim::address{pa};
  p.type = type;
  p.response_requested = type != access_type::WRITE;
  return p;
}

struct nodes {
  channel feed;
  std::vector<std::shared_ptr<ramulator2_test::driver_state>> drivers;
  std::unique_ptr<champsim::memory_backend> backend;

  void start(const champsim::runtime_config& cfg, bool warm = false, std::size_t cpu_count = 1)
  {
    backend = champsim::make_numa_memory(cfg, feed, cpu_count, [&](channel* input) {
      auto& state = drivers.emplace_back(std::make_shared<ramulator2_test::driver_state>());
      return champsim::make_ramulator2_memory_backend(std::make_unique<ramulator2_test::driver>(state, 64), {input});
    });
    auto& op = backend->clocked_component();
    op.initialize();
    op.warmup = warm;
    op.begin_phase();
  }

  void tick(int count = 1)
  {
    for (int i = 0; i < count; ++i)
      backend->clocked_component()._operate();
  }
};
} // namespace

TEST_CASE_METHOD(nodes, "Remote transit cannot hold up a faster local arrival", "[numa]")
{
  champsim::runtime_config cfg;
  cfg.set("numa.memory_policy=interleave");
  cfg.set("numa.extra_latency_ns=0,5;10,0");
  start(cfg);
  REQUIRE(backend->size().count() == (2 << 24));
  REQUIRE(feed.add_rq(packet(0, page + 64)));
  REQUIRE(feed.add_rq(packet(0, 2 * page + 64)));
  drivers[0]->complete_on_tick = {0};
  tick();
  REQUIRE(feed.returned.size() == 1);
  CHECK(feed.returned.front().address == champsim::address{2 * page + 64});
  CHECK(std::get<1>(drivers[0]->accepted.at(0)) == page + 64);
  CHECK(drivers[1]->accepted.empty());
  tick(7);
  REQUIRE(drivers[1]->accepted.empty());
  drivers[1]->complete_on_tick = {0};
  tick(); // 8 memory ticks of 625 ps
  REQUIRE(feed.returned.size() == 2);
  CHECK(feed.returned.back().address == champsim::address{page + 64});
  CHECK(std::get<1>(drivers[1]->accepted.at(0)) == 64);
  CHECK(std::get<2>(drivers[1]->accepted.at(0)) == 0);
  backend->clocked_component().end_phase(0);
  const auto stats = backend->statistics();
  REQUIRE(stats.roi_numa);
  CHECK(stats.roi_numa->paths[0][1].extra_latency_ps == 5000);
  CHECK(stats.roi_numa->paths[0][1].min_extra_latency_ps == 5000);
  CHECK(stats.roi_numa->paths[0][1].max_extra_latency_ps == 5000);
  CHECK(stats.roi_numa->paths[0][0].extra_latency_ps == 0);
  CHECK(stats.roi_numa->memory_cycles == 9);
  CHECK(stats.roi_numa->paths[0][1].outstanding_read_cycles == 8);
  CHECK(stats.roi_numa->paths[0][0].peak_outstanding_reads == 0);
  CHECK(stats.roi_ramulator2->completed_reads == 2);
  backend->finalize();
  for (const auto& d : drivers)
    CHECK(d->finalizations == 1);
}

TEST_CASE_METHOD(nodes, "Read concurrency follows each source through replies and phase boundaries", "[numa]")
{
  champsim::runtime_config cfg;
  cfg.set("numa.memory_policy=fixed");
  constexpr bool two_sources = champsim::defs::num_cpus >= 2;
  constexpr auto remote_cpu = two_sources ? 1u : 0u;
  cfg.set(two_sources ? "numa.cpu_to_node=0,1" : "numa.cpu_to_node=1");
  start(cfg, false, two_sources ? 2 : 1);
  CHECK(backend->statistics().sim_numa->memory_cycles == 0);
  REQUIRE(feed.add_rq(packet(remote_cpu, page)));
  REQUIRE(feed.add_rq(packet(remote_cpu, 2 * page)));
  if (two_sources)
    REQUIRE(feed.add_rq(packet(0, 3 * page)));
  tick(2);
  REQUIRE(drivers[0]->accepted.size() == (two_sources ? 3 : 2));
  CHECK(backend->statistics().sim_numa->paths[1][0].outstanding_read_cycles == 4);
  auto& op = backend->clocked_component();
  op.end_phase(0);
  op.begin_phase();
  tick(2);
  drivers[0]->complete_on_tick = {1};
  if (two_sources)
    drivers[0]->complete_on_tick.push_back(2);
  tick();
  op.end_phase(0);
  drivers[0]->complete_on_tick = {0};
  tick(2);
  const auto stats = backend->statistics();
  REQUIRE(stats.roi_numa);
  CHECK(stats.roi_numa->memory_cycles == 3);
  CHECK(stats.roi_numa->paths[0][0].outstanding_read_cycles == (two_sources ? 2 : 0));
  const auto& remote = stats.roi_numa->paths[1][0];
  CHECK(remote.reads == 0); // Both admissions preceded this phase.
  CHECK(remote.peak_outstanding_reads == 2);
  CHECK(remote.read_active_cycles == 3);
  CHECK(remote.outstanding_read_cycles == 5);
  CHECK(stats.sim_numa->memory_cycles == 5);
  CHECK(stats.sim_numa->paths[1][0].read_active_cycles == 3);
  CHECK(stats.sim_numa->paths[1][0].outstanding_read_cycles == 5);
  CHECK(stats.sim_numa->paths[1][0].read_mlp(5) == 1.0);
}

TEST_CASE_METHOD(nodes, "Writes and response-suppressed prefetches do not occupy a returning read slot", "[numa]")
{
  champsim::runtime_config cfg;
  start(cfg);
  auto prefetch = packet(0, page, access_type::PREFETCH);
  prefetch.response_requested = false;
  REQUIRE(feed.add_pq(prefetch));
  REQUIRE(feed.add_wq(packet(0, 2 * page, access_type::WRITE)));
  tick(3);
  const auto stats = *backend->statistics().sim_numa;
  const auto& local = stats.paths[0][0];
  CHECK(local.reads == 1);
  CHECK(local.writes == 1);
  CHECK(local.outstanding_read_cycles == 0);
  CHECK(local.read_active_cycles == 0);
  CHECK(local.peak_outstanding_reads == 0);
  CHECK(local.read_mlp(local.read_active_cycles) == 0.0);
}

TEST_CASE_METHOD(nodes, "Controller transit is common to both homes and does not serialize requests", "[numa]")
{
  const bool warm = GENERATE(false, true);
  champsim::runtime_config cfg;
  cfg.set("numa.memory_policy=interleave");
  cfg.set("numa.extra_latency_ns=0,5;10,0");
  cfg.set("numa.controller_latency_ns=10");
  start(cfg, warm);
  CHECK(backend->max_transport_delay() >= champsim::chrono::nanoseconds{20});
  REQUIRE(feed.add_rq(packet(0, page)));
  REQUIRE(feed.add_rq(packet(0, 2 * page)));
  REQUIRE(feed.add_wq(packet(0, 4 * page, access_type::WRITE)));
  if (!warm) {
    tick(16); // 625 ps per controller tick
    CHECK(drivers[0]->accepted.empty());
    CHECK(drivers[1]->accepted.empty());
  }
  tick();
  CHECK(drivers[0]->accepted.size() == (warm ? 0 : 2));
  if (warm)
    CHECK(feed.returned.size() == 2); // Warmup replies bypass the timing driver.
  if (!warm) {
    tick(7);
    CHECK(drivers[1]->accepted.empty());
    tick();
  }
  CHECK(drivers[1]->accepted.size() == (warm ? 0 : 1));
  const auto stats = *backend->statistics().sim_numa;
  CHECK(stats.paths[0][0].controller_latency_ps == (warm ? 0 : 20000));
  CHECK(stats.paths[0][1].controller_latency_ps == (warm ? 0 : 10000));
  CHECK(stats.paths[0][0].extra_latency_ps == 0);
  CHECK(stats.paths[0][1].extra_latency_ps == (warm ? 0 : 5000));
}

TEST_CASE_METHOD(nodes, "Variable remote delay preserves write ordering and samples only successful admissions", "[numa]")
{
  champsim::runtime_config cfg;
  cfg.set("numa.memory_policy=fixed");
  cfg.set("numa.fixed_node=1");
  cfg.set("numa.extra_latency_ns=0,5;5,0");
  cfg.set("numa.latency_jitter_ns=0,5;0,0");
  cfg.set("numa.jitter_window_cycles=4");
  start(cfg, true);
  CHECK(backend->max_transport_delay() == champsim::chrono::picoseconds{10625});
  REQUIRE(feed.add_rq(packet(0, page)));
  tick(5);
  REQUIRE(feed.returned.size() == 1);
  const auto warm = backend->statistics().sim_numa->paths[0][1];
  CHECK(warm.extra_latency_ps == 0);
  CHECK(warm.max_extra_latency_ps == 0);
  auto& op = backend->clocked_component();
  op.end_phase(0);
  op.warmup = false;
  op.begin_phase();

  // The first window costs 3 ns. The second costs zero, allowing an
  // independent read past the write but never a read of the written line.
  REQUIRE(feed.add_wq(packet(0, page, access_type::WRITE)));
  tick(4);
  REQUIRE(drivers[1]->attempts.empty());
  REQUIRE(feed.add_rq(packet(0, 2 * page)));
  REQUIRE(feed.add_rq(packet(0, page)));
  tick();
  REQUIRE(drivers[1]->accepted.size() == 1);
  CHECK(std::get<1>(drivers[1]->accepted.at(0)) == page);
  drivers[1]->decisions = {false, true};
  tick(2); // Controller backpressure on the first write attempt.
  REQUIRE(drivers[1]->accepted.size() == 2);
  CHECK(std::get<0>(drivers[1]->accepted.at(1)));
  CHECK(feed.RQ.size() == 1);
  tick();
  REQUIRE(drivers[1]->accepted.size() == 3);
  CHECK_FALSE(std::get<0>(drivers[1]->accepted.at(2)));
  CHECK(std::get<1>(drivers[1]->accepted.at(2)) == 0);
  CHECK(feed.RQ.empty());
  REQUIRE(feed.add_rq(packet(0, 3 * page)));
  tick(); // Tick 8 starts the third window, now costing 1 ns.
  op.end_phase(0);
  const auto path = backend->statistics().roi_numa->paths[0][1];
  CHECK(path.reads == 3);
  CHECK(path.writes == 1);
  CHECK(path.extra_latency_ps == 4000);
  CHECK(path.min_extra_latency_ps == 0);
  CHECK(path.max_extra_latency_ps == 3000);
}

TEST_CASE_METHOD(nodes, "Invalid controller transit times are rejected", "[numa]")
{
  champsim::runtime_config cfg;
  cfg.set(GENERATE("numa.controller_latency_ns=-1", "numa.controller_latency_ns=1000001"));
  REQUIRE_THROWS_AS(start(cfg), std::runtime_error);
}

TEST_CASE_METHOD(nodes, "Remote reads serialize without blocking a write on the reverse link", "[numa]")
{
  champsim::runtime_config cfg;
  cfg.set("numa.memory_policy=interleave");
  cfg.set("numa.bandwidth_mbps=12800"); // 5 ns per 64 B, per direction
  start(cfg);
  REQUIRE(feed.add_rq(packet(0, page)));
  REQUIRE(feed.add_rq(packet(0, 3 * page)));
  REQUIRE(feed.add_wq(packet(0, 5 * page, access_type::WRITE)));
  tick(8);
  CHECK(drivers[0]->accepted.empty());
  CHECK(drivers[1]->accepted.empty());
  tick();
  REQUIRE(drivers[1]->accepted.size() == 2);
  CHECK(std::get<0>(drivers[1]->accepted.back()));
  tick(8);
  REQUIRE(drivers[1]->accepted.size() == 3);
  const auto stats = *backend->statistics().sim_numa;
  CHECK(stats.paths[0][1].serialization_ps == 15000);
  CHECK(stats.paths[0][1].queue_delay_ps == 5000);
}

TEST_CASE_METHOD(nodes, "A full node retries without double counting, including a rejected write to the same block", "[numa]")
{
  champsim::runtime_config cfg;
  cfg.set("numa.queue_size=1");
  cfg.set("numa.memory_policy=fixed");
  start(cfg);
  drivers[0]->decisions = {false, true};
  REQUIRE(feed.add_wq(packet(0, page, access_type::WRITE)));
  tick();
  REQUIRE(drivers[0]->accepted.empty());
  REQUIRE(feed.add_rq(packet(0, page)));
  tick();
  REQUIRE(feed.RQ.size() == 1);
  REQUIRE(drivers[0]->accepted.size() == 1);
  CHECK(std::get<0>(drivers[0]->accepted.front()));
  tick();
  CHECK(feed.RQ.empty());
  const auto stats = *backend->statistics().sim_numa;
  CHECK(stats.paths[0][0].writes == 1);
  CHECK(stats.paths[0][0].reads == 1);
  CHECK(stats.queue_full_cycles == 1);
}

TEST_CASE_METHOD(nodes, "Warm placement survives the phase boundary without carrying its event counters", "[numa]")
{
  champsim::runtime_config cfg;
  cfg.set("numa.remote_latency_ns=15");
  cfg.set("numa.memory_policy=fixed");
  cfg.set("numa.fixed_node=1");
  start(cfg, true);
  REQUIRE(feed.add_rq(packet(0, page)));
  tick();
  REQUIRE(feed.returned.size() == 1);
  auto& op = backend->clocked_component();
  op.end_phase(0);
  op.warmup = false;
  op.begin_phase();
  REQUIRE(feed.add_rq(packet(0, 2 * page)));
  REQUIRE(feed.add_pq(packet(0, 2 << 24, access_type::PREFETCH)));
  tick();
  REQUIRE(feed.returned.size() == 2);
  tick(24);
  REQUIRE(drivers[1]->accepted.size() == 1);
  CHECK(std::get<1>(drivers[1]->accepted.front()) == page);
  const auto stats = backend->statistics();
  CHECK(stats.sim_ramulator2->out_of_range_prefetches == 1);
  CHECK(stats.sim_numa->paths[1][1].reads == 0);
  CHECK(stats.sim_numa->paths[0][1].reads == 1);
  CHECK(stats.sim_numa->paths[0][1].extra_latency_ps == 15000);
}
