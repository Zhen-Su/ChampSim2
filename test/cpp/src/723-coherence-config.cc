#include <catch.hpp>
#include <limits>

#include "coherence_config.h"
#include "runtime_config.h"

TEST_CASE("Coherence is optional and defaults to a single shared domain", "[coherence][coherence-config]")
{
  champsim::runtime_config cfg;
  const champsim::coherence_config defaults{cfg, 3};
  CHECK_FALSE(defaults.enabled);
  CHECK((defaults.cpu_to_node == std::vector<std::size_t>{0, 0, 0}));
  CHECK(defaults.bandwidth_mbps == 0);
  CHECK(defaults.store_merge_limit == 1);
  CHECK_FALSE(defaults.snoop_interlock);
  CHECK(defaults.remote_forward_recovery_ns == 0);
  REQUIRE(defaults.handoff_ns.size() == 1);
  CHECK(defaults.handoff_ns.at(0).at(0) == 50);

  cfg.set("coherence.enabled=true");
  cfg.set("coherence.handoff_ns=1000000");
  cfg.set("coherence.bandwidth_mbps=4294967295");
  const champsim::coherence_config single{cfg, 1};
  CHECK(single.enabled);
  CHECK(single.cpu_to_node.at(0) == 0);
  CHECK(single.handoff_ns.at(0).at(0) == 1'000'000);
  CHECK(single.bandwidth_mbps == std::numeric_limits<uint32_t>::max());
  CHECK(cfg.unconsulted_keys().empty());
}

TEST_CASE("Coherence uses NUMA placement but models independent directed handoff costs", "[coherence][coherence-config]")
{
  champsim::runtime_config cfg;
  cfg.set("coherence.enabled=true");
  cfg.set("numa.enabled=true");
  cfg.set("numa.nodes=2");
  cfg.set("numa.cpu_to_node=1,0,1");
  cfg.set("numa.extra_latency_ns=0,80;85,0");
  cfg.set("numa.bandwidth_mbps=15000");
  const champsim::coherence_config defaults{cfg, 3};
  CHECK((defaults.cpu_to_node == std::vector<std::size_t>{1, 0, 1}));
  CHECK((defaults.handoff_ns == std::vector<std::vector<uint64_t>>{{50, 50}, {50, 50}}));
  CHECK(defaults.bandwidth_mbps == 0);

  cfg.set("coherence.handoff_ns=17, 30; 49, 0");
  cfg.set("coherence.bandwidth_mbps=24000");
  cfg.set("coherence.remote_forward_recovery_ns=20");
  const champsim::coherence_config directed{cfg, 3};
  CHECK((directed.handoff_ns == std::vector<std::vector<uint64_t>>{{17, 30}, {49, 0}}));
  CHECK(directed.bandwidth_mbps == 24000);
  CHECK(directed.remote_forward_recovery_ns == 20);
  CHECK(cfg.unconsulted_keys().empty());
}

TEST_CASE("Coherence retains nodes without CPUs when sizing the handoff matrix", "[coherence][coherence-config]")
{
  champsim::runtime_config cfg;
  cfg.set("numa.enabled=true");
  cfg.set("numa.nodes=3");
  cfg.set("coherence.enabled=true");
  cfg.set("coherence.handoff_ns=");
  const champsim::coherence_config one_cpu{cfg, 1};
  CHECK(one_cpu.cpu_to_node.at(0) == 0);
  CHECK(one_cpu.handoff_ns.at(2).at(2) == 50);
}

TEST_CASE("Coherence rejects malformed and out-of-range configuration", "[coherence][coherence-config]")
{
  const auto invalid =
      GENERATE("enabled=1", "bandwidth_mbps=-1", "bandwidth_mbps=4294967296", "handoff_ns=3", "handoff_ns=1,2;3", "handoff_ns=1,2;3,4;", "handoff_ns=1,2;3,4,5",
               "handoff_ns=1,2;-3,4", "handoff_ns=0,1;1,1000001", "handoff_ns=1,2;3, ", "handoff_ns=1,2;3,4x", "handoff_ns=0,18446744073709551616;1,0",
               "store_merge_limit=0", "store_merge_limit=4294967296", "snoop_interlock=1", "remote_forward_recovery_ns=-1",
               "remote_forward_recovery_ns=4294967296");
  CAPTURE(invalid);
  champsim::runtime_config cfg;
  cfg.set("numa.enabled=true");
  cfg.set(std::string{"coherence."} + invalid);
  CHECK_THROWS_WITH(champsim::coherence_config(cfg, 2), Catch::Matchers::ContainsSubstring("coherence."));
}
