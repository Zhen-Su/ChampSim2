#include <catch.hpp>
#include <sstream>
#include <nlohmann/json.hpp>

#include "coherence.h"
#include "runtime_config.h"
#include "stats_printer.h"
#include <toml++/toml.hpp>

namespace
{
using champsim::coherence_level;
using champsim::coherence_request;
using champsim::chrono::picoseconds;
using time_point = champsim::chrono::clock::time_point;
constexpr champsim::address line_a{0x8000};
constexpr champsim::address line_b{0x8040};

champsim::coherence_directory make_directory(uint64_t rate = 0)
{
  champsim::runtime_config cfg;
  cfg.set("coherence.enabled=true");
  cfg.set("numa.enabled=true");
  cfg.set("numa.cpu_to_node=0,1,1");
  cfg.set("coherence.handoff_ns=3,19;17,4");
  cfg.set("coherence.bandwidth_mbps=" + std::to_string(rate));
  return champsim::coherence_directory{champsim::coherence_config{cfg, 3}};
}

void store(champsim::coherence_directory& dir, champsim::address pa, uint8_t width = 8)
{
  coherence_request req;
  REQUIRE(dir.ready(req, pa, 0, true, width, {}, false));
  dir.install(pa, 0, coherence_level::l1d);
  dir.install(pa, 0, coherence_level::l2);
  dir.complete(pa);
}
} // namespace

TEST_CASE("One ACK per peer, including a peer with two levels and a peer with only L2", "[coherence]")
{
  auto dir = make_directory();
  dir.install(line_a, 0, coherence_level::l1d);
  dir.install(line_a, 1, coherence_level::l1d);
  dir.install(line_a, 1, coherence_level::l2);
  dir.install(line_a, 2, coherence_level::l2);
  coherence_request write;
  REQUIRE_FALSE(dir.ready(write, line_a, 0, true, 8, {}, false));
  CHECK_FALSE(write.transfer);
  CHECK(write.time == time_point{picoseconds{19000}});
  REQUIRE(dir.ready(write, line_a, 0, true, 8, write.time, false));
  const auto stats = dir.statistics();
  CHECK(stats.invalidations == 2);
  CHECK(stats.acknowledgements == 2);
  CHECK(stats.upgrades == 1);
  CHECK(stats.remote_bytes == 32);
  CHECK(stats.service_ps == 19000);
  CHECK(stats.queue_delay_ps == 0);
}

TEST_CASE("Only the last private eviction removes the writer as a data source", "[coherence]")
{
  const bool evict_both = GENERATE(false, true);
  auto dir = make_directory();
  store(dir, line_a);
  dir.evict(line_a, 0, coherence_level::l1d);
  if (evict_both)
    dir.evict(line_a, 0, coherence_level::l2);
  dir.reset_stats();
  coherence_request read;
  CHECK(dir.ready(read, line_a, 1, false, 8, {}, false) == evict_both);
  CHECK(read.transfer == !evict_both);
  CHECK(dir.statistics().remote_transfers == (evict_both ? 0 : 1));
  CHECK(dir.statistics().service_ps == (evict_both ? 0 : 17000));
}

TEST_CASE("Independent lines contend on directed links while requests to one line wait in FIFO order", "[coherence]")
{
  auto dir = make_directory(8000); // 1 ns per control packet, 8 ns per line.
  store(dir, line_a);
  store(dir, line_b);
  dir.reset_stats();
  coherence_request a, b, next;
  REQUIRE_FALSE(dir.ready(a, line_a, 1, false, 8, {}, false));
  REQUIRE_FALSE(dir.ready(b, line_b, 2, false, 8, {}, false));
  CHECK(a.time == time_point{picoseconds{26000}});
  CHECK(b.time == time_point{picoseconds{34000}});
  CHECK(dir.statistics().queue_delay_ps == 8000);
  CHECK(dir.statistics().service_ps == 52000);
  CHECK(dir.statistics().remote_bytes == 144);
  REQUIRE_FALSE(dir.ready(next, line_a, 0, true, 8, {}, false));
  REQUIRE_FALSE(dir.ready(next, line_a, 0, true, 8, b.time, false));
  dir.install(line_a, 1, coherence_level::l1d);
  dir.complete(line_a);
  REQUIRE_FALSE(dir.ready(next, line_a, 0, true, 8, b.time, false));
  CHECK(next.granted);
  CHECK(dir.statistics().line_wait_ps == 34000);
  CHECK(dir.statistics().upgrades == 1);
}

TEST_CASE("A reverse request can use the link before a previously scheduled response", "[coherence]")
{
  auto dir = make_directory(8000);
  store(dir, line_a);
  coherence_request write;
  REQUIRE(dir.ready(write, line_b, 1, true, 8, {}, false));
  dir.install(line_b, 1, coherence_level::l1d);
  dir.complete(line_b);
  dir.reset_stats();
  coherence_request a, b;
  REQUIRE_FALSE(dir.ready(a, line_a, 1, false, 8, {}, false));
  REQUIRE_FALSE(dir.ready(b, line_b, 0, false, 8, {}, false));
  CHECK(a.time == time_point{picoseconds{26000}});
  CHECK(b.time == time_point{picoseconds{28000}});
  CHECK(dir.statistics().queue_delay_ps == 0);
}

TEST_CASE("False sharing requires a known nonoverlapping byte range and a different writer", "[coherence]")
{
  const auto width = GENERATE(0u, 4u, 8u);
  const auto offset = GENERATE(0u, 4u, 8u);
  auto dir = make_directory();
  store(dir, line_a, static_cast<uint8_t>(width));
  dir.reset_stats();
  coherence_request req;
  const champsim::address pa{0x8000 + offset};
  CHECK_FALSE(dir.ready(req, pa, 1, true, 8, {}, false));
  REQUIRE(req.transfer);
  CHECK(dir.statistics().ownership_changes == 1);
  CHECK(dir.statistics().false_sharing_candidates == (width > 0 && offset >= width ? 1 : 0));
  CHECK(dir.statistics().control_bytes == 16);
  CHECK(dir.statistics().remote_bytes == 80);
}

TEST_CASE("A snoop interlock holds only a displaced copy until acknowledgement", "[coherence]")
{
  const bool enabled = GENERATE(true, false);
  champsim::runtime_config cfg;
  cfg.set("coherence.enabled=true");
  cfg.set(enabled ? "coherence.snoop_interlock=true" : "coherence.snoop_interlock=false");
  champsim::coherence_directory dir{champsim::coherence_config{cfg, 3}};
  store(dir, line_a);
  coherence_request req;
  REQUIRE_FALSE(dir.ready(req, line_a, 1, true, 8, {}, false));
  const time_point early{picoseconds{100}};
  CHECK(dir.forward_ready(line_a, 1, early) == early);
  CHECK(dir.forward_ready(line_a, 2, early) == early);
  CHECK(dir.forward_ready(line_b, 0, early) == early);
  CHECK(dir.forward_ready(line_a, 0, req.time) == req.time);
  CHECK(dir.forward_ready(champsim::address{0x8008}, 0, early) == (enabled ? req.time : early));
  CHECK(dir.statistics().interlocked_forwards == (enabled ? 1 : 0));
  CHECK(dir.statistics().forward_wait_ps == (enabled ? 49900 : 0));
  dir.evict(line_a, 0, coherence_level::l1d);
  dir.evict(line_a, 0, coherence_level::l2);
  CHECK(dir.forward_ready(line_a, 0, early) == early);
}

TEST_CASE("Recovery only delays a forwarding collision with an outstanding remote invalidation", "[coherence]")
{
  const bool remote = GENERATE(true, false);
  champsim::runtime_config cfg;
  cfg.set("coherence.enabled=true");
  cfg.set("numa.enabled=true");
  cfg.set("numa.cpu_to_node=0,1,0");
  cfg.set("coherence.snoop_interlock=true");
  cfg.set("coherence.remote_forward_recovery_ns=20");
  champsim::coherence_directory dir{champsim::coherence_config{cfg, 3}};
  store(dir, line_a);
  coherence_request req;
  REQUIRE_FALSE(dir.ready(req, line_a, remote ? 1 : 2, true, 8, {}, false));
  REQUIRE(req.time == time_point{picoseconds{50000}});
  const auto restart = req.time + picoseconds{remote ? 20000 : 0};
  CHECK(dir.forward_ready(line_a, 0, {}) == restart);
  CHECK(dir.forward_ready(line_a, 0, req.time) == req.time);
  CHECK(dir.statistics().forward_wait_ps == restart.time_since_epoch().count());
  CHECK(dir.statistics().service_ps == 50000);
  CHECK(dir.max_transport_delay() >= restart.time_since_epoch());
}

TEST_CASE("Optional phase coherence statistics agree in all output formats", "[coherence]")
{
  const bool enabled = GENERATE(false, true);
  std::vector<champsim::phase_stats> phases(1);
  auto& phase = phases.front();
  phase.name = "Simulation";
  phase.roi_dram_stats.resize(1);
  if (enabled)
    phase.coherence.emplace().remote_transfers = 42;
  std::ostringstream toml, json, plain;
  champsim::toml_printer{toml, true}.print(phases);
  champsim::json_printer{json}.print(phases);
  champsim::plain_printer{plain}.print(phase);
  const auto doc = toml::parse(toml.str());
  const auto parsed = nlohmann::json::parse(json.str()).at(0);
  for (auto section : {"roi", "sim"}) {
    auto table = doc["phase"]["simulation"][section]["coherence"];
    CHECK(static_cast<bool>(table) == enabled);
    CHECK(parsed.at(section).contains("coherence") == enabled);
    if (enabled) {
      CHECK(table["remote_transfers"].value_or(-1) == 42);
      CHECK(parsed.at(section).at("coherence").at("remote_transfers") == 42);
    }
  }
  CHECK((plain.str().find("remote_transfers = 42") != std::string::npos) == enabled);
}
