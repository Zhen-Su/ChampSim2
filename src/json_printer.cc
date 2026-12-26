/*
 *    Copyright 2023 The ChampSim Contributors
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 * http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include <algorithm>
#include <cmath>
#include <type_traits>
#include <utility>
#include <fmt/core.h>
#include <nlohmann/json.hpp>

#include "stats_printer.h"

void to_json(nlohmann::json& j, const O3_CPU::stats_type& stats)
{
  const auto total_mispredictions = champsim::stats::branch_total(stats.branch_type_misses);

  std::map<std::string, std::size_t> mpki{};
  for (auto type : champsim::stats::reported_branch_types) {
    mpki.emplace(branch_type_names.at(champsim::to_underlying(type)), stats.branch_type_misses.value_or(type, 0));
  }

  j = nlohmann::json{{"instructions", stats.instrs()},
                     {"cycles", stats.cycles()},
                     {"Avg ROB occupancy at mispredict", std::ceil(stats.total_rob_occupancy_at_branch_mispredict) / std::ceil(total_mispredictions)},
                     {"mispredict", mpki},
                     {"cycles on wrong path", stats.cycles_on_wrong_path},
                     {"CycWPKI", std::kilo::num * std::ceil(stats.cycles_on_wrong_path) / std::ceil(stats.instrs())}};
}

void to_json(nlohmann::json& j, const CACHE::stats_type& stats)
{
  using hits_value_type = typename decltype(stats.hits)::value_type;
  using misses_value_type = typename decltype(stats.misses)::value_type;
  using miss_merge_value_type = typename decltype(stats.miss_merge)::value_type;
  using fill_value_type = typename decltype(stats.fill)::value_type;

  std::map<std::string, nlohmann::json> statsmap;
  statsmap.emplace("prefetch requested", stats.pf_requested);
  statsmap.emplace("prefetch issued", stats.pf_issued);
  statsmap.emplace("useful prefetch", stats.pf_useful);
  statsmap.emplace("useless prefetch", stats.pf_useless);
  statsmap.emplace("background_attempts", stats.background_attempts);
  statsmap.emplace("background_evictions", stats.background_evictions);
  statsmap.emplace("occupancy", nlohmann::json{{"capacity_lines", stats.capacity_lines},
                                               {"start_valid_lines", stats.start_occupancy.valid_lines},
                                               {"start_dirty_lines", stats.start_occupancy.dirty_lines},
                                               {"start_pte_lines", stats.start_occupancy.pte_lines},
                                               {"end_valid_lines", stats.end_occupancy.valid_lines},
                                               {"end_dirty_lines", stats.end_occupancy.dirty_lines},
                                               {"end_pte_lines", stats.end_occupancy.pte_lines}});

  uint64_t total_downstream_demands = stats.fill.total();
  for (std::size_t cpu = 0; cpu < NUM_CPUS; ++cpu)
    total_downstream_demands -= stats.fill.value_or(std::pair{access_type::PREFETCH, cpu}, fill_value_type{});

  statsmap.emplace("miss latency", std::ceil(stats.total_miss_latency_cycles) / std::ceil(total_downstream_demands));
  for (const auto type : {access_type::LOAD, access_type::RFO, access_type::PREFETCH, access_type::WRITE, access_type::TRANSLATION}) {
    std::vector<hits_value_type> hits;
    std::vector<misses_value_type> misses;
    std::vector<miss_merge_value_type> miss_merges;

    for (std::size_t cpu = 0; cpu < NUM_CPUS; ++cpu) {
      hits.push_back(stats.hits.value_or(std::pair{type, cpu}, hits_value_type{}));
      misses.push_back(stats.misses.value_or(std::pair{type, cpu}, misses_value_type{}));
      miss_merges.push_back(stats.miss_merge.value_or(std::pair{type, cpu}, miss_merge_value_type{}));
    }

    statsmap.emplace(access_type_names.at(champsim::to_underlying(type)), nlohmann::json{{"hit", hits}, {"miss", misses}, {"miss_merge", miss_merges}});
  }

  j = statsmap;
}

void to_json(nlohmann::json& j, const dram_stats stats)
{
  j = nlohmann::json{{"RQ ROW_BUFFER_HIT", stats.RQ_ROW_BUFFER_HIT},
                     {"RQ ROW_BUFFER_MISS", stats.RQ_ROW_BUFFER_MISS},
                     {"WQ ROW_BUFFER_HIT", stats.WQ_ROW_BUFFER_HIT},
                     {"WQ ROW_BUFFER_MISS", stats.WQ_ROW_BUFFER_MISS},
                     {"AVG DBUS CONGESTED CYCLE", (std::ceil(stats.dbus_cycle_congested) / std::ceil(stats.dbus_count_congested))},
                     {"REFRESHES ISSUED", stats.refresh_cycles}};
}

namespace champsim
{
void to_json(nlohmann::json& j, const ramulator2_statistics& stats)
{
  j = {{"adapter",
        {{"accepted_reads", stats.accepted_reads},
         {"accepted_writes", stats.accepted_writes},
         {"completed_reads", stats.completed_reads},
         {"completed_writes", stats.completed_writes},
         {"accepted_fragments", stats.accepted_fragments},
         {"completed_fragments", stats.completed_fragments},
         {"rejected_submissions", stats.rejected_submissions},
         {"out_of_range_prefetches", stats.out_of_range_prefetches},
         {"outstanding_parents", stats.outstanding_parents},
         {"outstanding_fragments", stats.outstanding_fragments},
         {"total_read_latency_ps", stats.total_read_latency_ps},
         {"read_latency_samples", stats.read_latency_samples}}},
       {"native_yaml", stats.native.yaml},
       {"native", nlohmann::json::object()}};
  for (const auto& statistic : stats.native.values) {
    auto* node = &j["native"];
    for (const auto& component : statistic.path) {
      node = &(*node)[component];
    }
    std::visit(
        [node](const auto& value) {
          using type = std::decay_t<decltype(value)>;
          if constexpr (std::is_same_v<type, double>) {
            // JSON has no nonfinite number literals. Preserve their identity as
            // strings instead of collapsing NaN and both infinities to null.
            if (!std::isfinite(value)) {
              *node = fmt::format("{}", value);
              return;
            }
          }
          *node = value;
        },
        statistic.value);
  }
}

void to_json(nlohmann::json& j, const numa_statistics& stats)
{
  const auto [local, remote] = champsim::stats::numa_request_counts(stats);
  j = {{"local_requests", local}, {"remote_requests", remote}, {"queue_full_cycles", stats.queue_full_cycles}, {"memory_cycles", stats.memory_cycles}};
  for (std::size_t source = 0; source < stats.paths.size(); ++source) {
    const auto& row = stats.paths[source];
    auto& node = j[fmt::format("node{}", source)];
    for (std::size_t home = 0; home < row.size(); ++home) {
      const auto& counters = row[home];
      node[fmt::format("to_node{}", home)] = {{"reads", counters.reads},
                                              {"writes", counters.writes},
                                              {"read_bytes", counters.read_bytes},
                                              {"write_bytes", counters.write_bytes},
                                              {"extra_latency_ps", counters.extra_latency_ps},
                                              {"min_extra_latency_ps", counters.min_extra_latency_ps},
                                              {"max_extra_latency_ps", counters.max_extra_latency_ps},
                                              {"controller_latency_ps", counters.controller_latency_ps},
                                              {"outstanding_read_cycles", counters.outstanding_read_cycles},
                                              {"read_active_cycles", counters.read_active_cycles},
                                              {"peak_outstanding_reads", counters.peak_outstanding_reads},
                                              {"read_mlp", counters.read_mlp(stats.memory_cycles)},
                                              {"active_read_mlp", counters.read_mlp(counters.read_active_cycles)},
                                              {"serialization_ps", counters.serialization_ps},
                                              {"queue_delay_ps", counters.queue_delay_ps}};
    }
  }
}

void to_json(nlohmann::json& j, const champsim::phase_stats& stats)
{
  const auto add_memory = [&stats](auto& section, const auto& channels, const auto& native, const auto& numa) {
    if (native) {
      section.emplace("ramulator2", *native);
    } else {
      auto& dram = section.emplace("DRAM", channels).first->second;
      if (numa) {
        for (std::size_t i = 0; i < channels.size(); ++i) {
          dram.at(i)["name"] = channels[i].name;
        }
      }
    }
    if (numa) {
      section.emplace("numa", *numa);
    }
    if (stats.coherence) {
      auto& counters = section["coherence"];
      for (const auto& [name, value] : stats.coherence->counters())
        counters[name] = value;
    }
  };

  std::map<std::string, nlohmann::json> roi_stats;
  roi_stats.emplace("cores", stats.roi_cpu_stats);
  add_memory(roi_stats, stats.roi_dram_stats, stats.roi_ramulator2, stats.roi_numa);
  for (auto x : stats.roi_cache_stats) {
    roi_stats.emplace(x.name, x);
  }

  std::map<std::string, nlohmann::json> sim_stats;
  sim_stats.emplace("cores", stats.sim_cpu_stats);
  add_memory(sim_stats, stats.sim_dram_stats, stats.sim_ramulator2, stats.sim_numa);
  for (auto x : stats.sim_cache_stats) {
    sim_stats.emplace(x.name, x);
  }

  std::map<std::string, nlohmann::json> statsmap{{"name", stats.name}, {"traces", stats.trace_names}};
  statsmap.emplace("roi", roi_stats);
  statsmap.emplace("sim", sim_stats);
  j = statsmap;
}
} // namespace champsim

void champsim::json_printer::print(std::vector<phase_stats>& stats) { stream << nlohmann::json::array_t{std::begin(stats), std::end(stats)}; }
