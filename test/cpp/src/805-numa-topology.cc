#include <catch.hpp>
#include <limits>
#include <set>

#include "defs.h"
#include "numa_topology.h"
#include "runtime_config.h"

namespace
{
constexpr uint64_t page = champsim::defs::page_size;
using location = std::pair<std::size_t, uint64_t>;
} // namespace

TEST_CASE("NUMA maps CPUs independently of the number of memory nodes", "[numa][numa-topology]")
{
  champsim::runtime_config cfg;
  cfg.set("numa.remote_latency_ns=35");
  const champsim::numa_topology defaults{cfg, 3, page};
  CHECK(defaults.nodes == 2);
  CHECK((defaults.cpu_to_node == std::vector<std::size_t>{0, 1, 0}));
  CHECK(defaults.extra_latency_ns[0][1] == 35);
  CHECK(defaults.extra_latency_ns[1][1] == 0);
  CHECK(defaults.path_latency_ns(0, 1, 0) == 35);
  CHECK(defaults.path_latency_ns(0, 1, 100000) == 35);
  CHECK(defaults.bandwidth_mbps == 0);
  CHECK(defaults.queue_size == 64);

  cfg.set("numa.cpu_to_node=1");
  const champsim::numa_topology single_cpu{cfg, 1, page};
  CHECK(single_cpu.cpu_to_node.at(0) == 1);

  cfg.set("numa.cpu_to_node=1, 1, 0");
  cfg.set("numa.extra_latency_ns=0, 40; 42, 0");
  cfg.set("numa.bandwidth_mbps=15000");
  cfg.set("numa.queue_size=8");
  const champsim::numa_topology custom{cfg, 3, page};
  CHECK((custom.cpu_to_node == std::vector<std::size_t>{1, 1, 0}));
  CHECK(custom.extra_latency_ns[0][1] == 40);
  CHECK(custom.extra_latency_ns[1][0] == 42);
  CHECK(custom.bandwidth_mbps == 15000);
  CHECK(custom.queue_size == 8);
  CHECK(cfg.unconsulted_keys().empty());
}

TEST_CASE("NUMA samples bounded path-specific latency at deterministic memory-clock boundaries", "[numa][numa-topology]")
{
  champsim::runtime_config cfg;
  cfg.set("numa.remote_latency_ns=10");
  cfg.set("numa.latency_jitter_ns=0,5;5,0");
  cfg.set("numa.jitter_window_cycles=4");
  cfg.set("numa.jitter_seed=0");
  const champsim::numa_topology first{cfg, 1, page}, repeat{cfg, 1, page};
  cfg.set("numa.jitter_seed=1");
  const champsim::numa_topology alternate{cfg, 1, page};
  CHECK(cfg.unconsulted_keys().empty());
  CHECK(first.path_latency_ns(0, 1, 0) == 8);
  CHECK(first.path_latency_ns(0, 1, 3) == 8);
  CHECK(first.path_latency_ns(0, 1, 4) == 5);
  CHECK(first.path_latency_ns(1, 0, 4) == 13);
  CHECK(alternate.path_latency_ns(0, 1, 0) == 6);
  for (uint64_t cycle = 0; cycle < 128; ++cycle) {
    const auto latency = first.path_latency_ns(0, 1, cycle);
    CHECK(latency >= 5);
    CHECK(latency <= 15);
    CHECK(first.path_latency_ns(0, 0, cycle) == 0);
    CHECK(repeat.path_latency_ns(0, 1, cycle) == latency);
  }
}

TEST_CASE("NUMA keeps page ownership across cores and spills to a free node on exhaustion", "[numa][numa-topology]")
{
  champsim::runtime_config cfg;
  cfg.set("numa.nodes=3");
  SECTION("First touch uses the requesting node")
  {
    champsim::numa_topology map{cfg, 3, 2 * page};
    CHECK((map.locate(2, 5 * page + 12) == location{2, 12}));
    CHECK((map.locate(1, 6 * page - 1) == location{2, page - 1}));
    CHECK((map.locate(2, 20) == location{2, page + 20}));
    CHECK((map.locate(2, page) == location{0, 0}));
  }
  SECTION("Fixed placement prefers one node regardless of which CPU touched a page first")
  {
    cfg.set("numa.memory_policy=fixed");
    cfg.set("numa.fixed_node=1");
    champsim::numa_topology map{cfg, 1, page};
    CHECK((map.locate(0, 2 * page + 4) == location{1, 4}));
    CHECK((map.locate(0, 0) == location{2, 0}));
    CHECK((map.locate(0, page) == location{0, 0}));
    CHECK((map.locate(0, 2 * page + 16) == location{1, 16}));
  }
}

TEST_CASE("Static NUMA policies select the local frame from the physical page number", "[numa][numa-topology]")
{
  champsim::runtime_config cfg;
  cfg.set("numa.nodes=3");
  cfg.set("numa.memory_policy=interleave");
  champsim::numa_topology stripes{cfg, 2, 2 * page};
  CHECK((stripes.locate(0, 4 * page + 42) == location{1, page + 42}));
  CHECK((stripes.locate(0, 2 * page) == location{2, 0}));

  cfg.set("numa.memory_policy=contiguous");
  champsim::numa_topology ranges{cfg, 2, 2 * page};
  CHECK((ranges.locate(0, 4 * page + 42) == location{2, 42}));
  CHECK((ranges.locate(0, 2 * page - 1) == location{0, 2 * page - 1}));
  CHECK((ranges.locate(1, 2 * page) == location{1, 0}));
}

TEST_CASE("Every physical page retains a distinct, reversible NUMA home up to total capacity", "[numa][numa-topology]")
{
  const auto policy = GENERATE("first_touch", "fixed", "interleave", "contiguous");
  CAPTURE(policy);
  champsim::runtime_config cfg;
  cfg.set(std::string{"numa.memory_policy="} + policy);
  cfg.set("numa.nodes=3");
  champsim::numa_topology map{cfg, 3, 4 * page};
  std::set<location> homes;
  for (uint64_t i = 0; i < 12; ++i) {
    const auto address = ((i * 5) % 12) * page;
    const auto home = map.locate(2, address);
    CHECK(home.first < 3);
    CHECK(home.second < 4 * page);
    CHECK(home.second % page == 0);
    REQUIRE(homes.insert(home).second);
    CHECK((map.locate(0, address + 7) == location{home.first, home.second + 7}));
  }
  CHECK_THROWS_AS(static_cast<void>(map.locate(0, 12 * page)), std::out_of_range);
  CHECK_THROWS_AS(static_cast<void>(map.locate(3, 0)), std::out_of_range);
}

TEST_CASE("NUMA validates dimensions, units and matrix entries before replay", "[numa][numa-topology]")
{
  const auto invalid =
      GENERATE("nodes=0", "nodes=65", "cpu_to_node=0", "cpu_to_node=1,2", "cpu_to_node=0,1,", "cpu_to_node=0,1x", "remote_latency_ns=-1",
               "remote_latency_ns=1000001", "extra_latency_ns=0,1;1", "extra_latency_ns=0,1;1,0;", "extra_latency_ns=1,0;0,0", "extra_latency_ns=0,-1;1,0",
               "extra_latency_ns=0, ;1,0", "extra_latency_ns=0,18446744073709551616;1,0", "extra_latency_ns=0,1000001;1,0", "fixed_node=2", "queue_size=0",
               "queue_size=1048577", "bandwidth_mbps=-1", "bandwidth_mbps=4294967296", "memory_policy=invalid",
               "jitter_window_cycles=0", "jitter_window_cycles=-1", "jitter_seed=-1", "latency_jitter_ns=0,5;0", "latency_jitter_ns=0,-1;0,0",
               "latency_jitter_ns=0,1;0,0", "latency_jitter_ns=1,0;0,0");
  CAPTURE(invalid);
  champsim::runtime_config cfg;
  cfg.set(std::string{"numa."} + invalid);
  CHECK_THROWS_AS(champsim::numa_topology(cfg, 2, page), std::runtime_error);
}

TEST_CASE("NUMA rejects invalid per-node and aggregate capacities", "[numa][numa-topology]")
{
  champsim::runtime_config cfg;
  CHECK_THROWS_AS(champsim::numa_topology(cfg, 1, 0), std::runtime_error);
  CHECK_THROWS_AS(champsim::numa_topology(cfg, 1, page + 1), std::runtime_error);
  CHECK_THROWS_AS(champsim::numa_topology(cfg, 1, uint64_t{1} << 62), std::runtime_error);
  CHECK_THROWS_AS(champsim::numa_topology(cfg, 1, std::numeric_limits<uint64_t>::max() - page + 1), std::runtime_error);
}
