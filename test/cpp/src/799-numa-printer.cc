#include <catch.hpp>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <nlohmann/json.hpp>

#include "numa_stats.h"
#include "stats_printer.h"
#include <toml++/toml.hpp>

TEST_CASE("NUMA printers distinguish request origins, memory homes and phase snapshots", "[numa]")
{
  std::vector<champsim::phase_stats> phases(1);
  auto& phase = phases.front();
  phase.name = "Simulation";
  phase.roi_dram_stats.resize(2);
  phase.roi_dram_stats[0].name = "node0.channel0";
  phase.roi_dram_stats[1].name = "node1.channel0";
  auto& roi = phase.roi_numa.emplace();
  roi.paths = {{{2, 1, 128, 64}, {3, 4, 192, 256, 70000, 3500, 800}}, {{5, 0, 320}, {}}};
  roi.queue_full_cycles = 6;
  roi.memory_cycles = 8;
  roi.paths.at(0).at(1).outstanding_read_cycles = 6;
  roi.paths.at(0).at(1).read_active_cycles = 4;
  roi.paths.at(0).at(1).peak_outstanding_reads = 2;
  roi.paths.at(0).at(1).controller_latency_ps = 245000;
  roi.paths.at(0).at(1).min_extra_latency_ps = 7000;
  roi.paths.at(0).at(1).max_extra_latency_ps = 13000;
  phase.sim_numa = roi;
  phase.sim_numa->paths[1][0].reads = 10;

  std::ostringstream report;
  champsim::toml_printer{report, true}.print(phases);
  const auto doc = toml::parse(report.str());
  const auto simulation = doc["phase"]["simulation"];
  const auto numa = simulation["roi"]["numa"];
  CHECK(numa["local_requests"].value_or(-1) == 3);
  CHECK(numa["remote_requests"].value_or(-1) == 12);
  CHECK(numa["queue_full_cycles"].value_or(-1) == 6);
  CHECK(numa["memory_cycles"].value_or(-1) == 8);
  const auto remote = numa["node0"]["to_node1"];
  CHECK(remote["reads"].value_or(-1) == 3);
  CHECK(remote["writes"].value_or(-1) == 4);
  CHECK(remote["read_bytes"].value_or(-1) == 192);
  CHECK(remote["write_bytes"].value_or(-1) == 256);
  CHECK(remote["extra_latency_ps"].value_or(-1) == 70000);
  CHECK(remote["min_extra_latency_ps"].value_or(-1) == 7000);
  CHECK(remote["max_extra_latency_ps"].value_or(-1) == 13000);
  CHECK(remote["controller_latency_ps"].value_or(-1) == 245000);
  CHECK(remote["outstanding_read_cycles"].value_or(-1) == 6);
  CHECK(remote["read_active_cycles"].value_or(-1) == 4);
  CHECK(remote["peak_outstanding_reads"].value_or(-1) == 2);
  CHECK(remote["read_mlp"].value_or(-1.0) == 0.75);
  CHECK(remote["active_read_mlp"].value_or(-1.0) == 1.5);
  CHECK(numa["node1"]["to_node1"]["active_read_mlp"].value_or(-1.0) == 0.0);
  CHECK(remote["serialization_ps"].value_or(-1) == 3500);
  CHECK(remote["queue_delay_ps"].value_or(-1) == 800);
  CHECK(numa["node1"]["to_node1"]["reads"].value_or(-1) == 0);
  CHECK(simulation["sim"]["numa"]["remote_requests"].value_or(-1) == 17);
  CHECK(simulation["roi"]["dram"]["channel1"]["name"].value<std::string>() == "node1.channel0");

  std::ostringstream json;
  champsim::json_printer{json}.print(phases);
  const auto parsed = nlohmann::json::parse(json.str());
  const auto& region = parsed.at(0).at("roi");
  CHECK(region.at("numa").at("node1").at("to_node0").at("reads") == 5);
  CHECK(region.at("numa").at("remote_requests") == 12);
  CHECK(region.at("numa").at("node0").at("to_node1").at("controller_latency_ps") == 245000);
  CHECK(region.at("numa").at("memory_cycles") == 8);
  const auto& remote_json = region.at("numa").at("node0").at("to_node1");
  CHECK(remote_json.at("min_extra_latency_ps") == 7000);
  CHECK(remote_json.at("max_extra_latency_ps") == 13000);
  CHECK(remote_json.at("outstanding_read_cycles") == 6);
  CHECK(remote_json.at("read_active_cycles") == 4);
  CHECK(remote_json.at("peak_outstanding_reads") == 2);
  CHECK(remote_json.at("read_mlp") == 0.75);
  CHECK(remote_json.at("active_read_mlp") == 1.5);
  CHECK(region.at("DRAM").at(1).at("name") == "node1.channel0");
  CHECK(parsed.at(0).at("sim").at("numa").at("remote_requests") == 17);

  std::ostringstream plain;
  champsim::plain_printer{plain}.print(phase);
  CHECK(plain.str().find("Local requests: 3 Remote requests: 12 Queue full cycles: 6") != std::string::npos);
}

TEST_CASE("No NUMA report is added when the backend supplies no NUMA counters", "[numa]")
{
  std::vector<champsim::phase_stats> phases(1);
  phases.front().name = "Simulation";
  phases.front().roi_dram_stats.resize(1);
  std::ostringstream report, json, plain;
  champsim::toml_printer{report, true}.print(phases);
  champsim::json_printer{json}.print(phases);
  champsim::plain_printer{plain}.print(phases);
  CHECK(report.str().find("numa") == std::string::npos);
  CHECK(json.str().find("numa") == std::string::npos);
  CHECK_FALSE(nlohmann::json::parse(json.str()).at(0).at("roi").at("DRAM").at(0).contains("name"));
  CHECK(plain.str().find("NUMA") == std::string::npos);
}

TEST_CASE("NUMA controllers label DRAM channels independently in simulation and ROI", "[numa]")
{
  champsim::memory_statistics total, node;
  node.sim_dram.resize(2);
  node.sim_dram.front().name = "Channel 0";
  node.sim_dram.back().name = "Channel 1";
  node.sim_dram.back().RQ_ROW_BUFFER_HIT = 7;
  node.roi_dram = node.sim_dram;
  node.roi_dram.back().RQ_ROW_BUFFER_HIT = 3;
  champsim::append_numa_node(total, node, 0);
  champsim::append_numa_node(total, node, 1);
  REQUIRE(total.sim_dram.size() == 4);
  REQUIRE(total.roi_dram.size() == 4);
  CHECK(total.sim_dram[0].name == "Node 0 Channel 0");
  CHECK(total.roi_dram[2].name == "Node 1 Channel 0");
  CHECK(total.sim_dram[3].name == "Node 1 Channel 1");
  CHECK(total.sim_dram[3].RQ_ROW_BUFFER_HIT == 7);
  CHECK(total.roi_dram[3].RQ_ROW_BUFFER_HIT == 3);
  CHECK_FALSE(total.sim_ramulator2);
  CHECK_FALSE(total.roi_ramulator2);
  CHECK_THROWS_AS(champsim::append_numa_node(total, node, 1), std::logic_error);
}

TEST_CASE("NUMA sums Ramulator2 counters but preserves per-node typed data and YAML", "[numa]")
{
  champsim::memory_statistics total, node;
  auto& live = node.sim_ramulator2.emplace();
  live.accepted_reads = 1;
  live.accepted_writes = 2;
  live.completed_reads = 3;
  live.completed_writes = 4;
  live.accepted_fragments = 5;
  live.completed_fragments = 6;
  live.rejected_submissions = 7;
  live.out_of_range_prefetches = 8;
  live.outstanding_parents = 9;
  live.outstanding_fragments = 10;
  live.total_read_latency_ps = 11;
  live.read_latency_samples = 12;
  live.native.yaml = "memory_system:\n  count: 3";
  live.native.values = {{{"memory_system", "count"}, int64_t{3}}};
  champsim::append_numa_node(total, node, 0);
  CHECK_FALSE(total.roi_ramulator2);
  node.roi_ramulator2 = live;
  live.native.yaml = "memory_system:\n  count: 4\n";
  live.native.values.front().value = int64_t{4};
  champsim::append_numa_node(total, node, 1);

  REQUIRE(total.roi_ramulator2);
  CHECK(total.roi_ramulator2->accepted_reads == 1);
  CHECK(total.roi_ramulator2->native.yaml == "node1:\n  memory_system:\n    count: 3\n");
  REQUIRE(total.sim_ramulator2);
  const auto& sim = *total.sim_ramulator2;
  CHECK(sim.accepted_reads == 2);
  CHECK(sim.accepted_writes == 4);
  CHECK(sim.completed_reads == 6);
  CHECK(sim.completed_writes == 8);
  CHECK(sim.accepted_fragments == 10);
  CHECK(sim.completed_fragments == 12);
  CHECK(sim.rejected_submissions == 14);
  CHECK(sim.out_of_range_prefetches == 16);
  CHECK(sim.outstanding_parents == 18);
  CHECK(sim.outstanding_fragments == 20);
  CHECK(sim.total_read_latency_ps == 22);
  CHECK(sim.read_latency_samples == 24);
  CHECK(sim.native.yaml == "node0:\n  memory_system:\n    count: 3\nnode1:\n  memory_system:\n    count: 4\n");
  std::vector<champsim::phase_stats> phases(1);
  phases[0].name = "Simulation";
  phases[0].sim_ramulator2 = sim;
  std::ostringstream report;
  champsim::toml_printer{report, true}.print(phases);
  const auto doc = toml::parse(report.str());
  const auto native = doc["phase"]["simulation"]["sim"]["ramulator2"]["native"];
  CHECK(native["node0"]["memory_system"]["count"].value_or(-1) == 3);
  CHECK(native["node1"]["memory_system"]["count"].value_or(-1) == 4);
  CHECK_THROWS_AS(champsim::append_numa_node(total, node, 1), std::logic_error);
}

TEST_CASE("NUMA rejects overflow and duplicate native leaves", "[numa]")
{
  champsim::memory_statistics total, node;
  auto& sim = node.sim_ramulator2.emplace();
  sim.total_read_latency_ps = std::numeric_limits<uint64_t>::max();
  champsim::append_numa_node(total, node, 0);
  sim.total_read_latency_ps = 1;
  CHECK_THROWS_AS(champsim::append_numa_node(total, node, 1), std::overflow_error);
  CHECK(total.sim_ramulator2->total_read_latency_ps == std::numeric_limits<uint64_t>::max());
  sim.total_read_latency_ps = 0;
  sim.native.values = {{{"same"}, int64_t{1}}, {{"same"}, int64_t{2}}};
  CHECK_THROWS_AS(champsim::append_numa_node(total, node, 1), std::logic_error);
}
