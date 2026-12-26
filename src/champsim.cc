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

#include "champsim.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <iostream>
#include <limits>
#include <numeric>
#include <stdexcept>
#include <vector>
#include <fmt/chrono.h>
#include <fmt/core.h>

#include "environment.h"
#include "event_listeners.h"
#include "ooo_cpu.h"
#include "operable.h"
#include "phase_info.h"
#include "tracereader.h"

const auto start_time = std::chrono::steady_clock::now();

std::chrono::seconds elapsed_time() { return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - start_time); }

namespace champsim
{
long do_cycle(std::vector<std::reference_wrapper<operable>>& operables, const std::vector<std::reference_wrapper<O3_CPU>>& cpus,
              std::vector<tracereader>& traces, const std::vector<std::size_t>& trace_index, std::vector<long long>& remaining,
              champsim::chrono::clock& global_clock)
{
  std::sort(std::begin(operables), std::end(operables),
            [](const champsim::operable& lhs, const champsim::operable& rhs) { return lhs.current_time < rhs.current_time; });

  // Operate
  long progress{0};
  for (champsim::operable& op : operables) {
    progress += op.operate_on(global_clock);
  }

  // Read from trace
  for (O3_CPU& cpu : cpus) {
    auto& trace = traces.at(trace_index.at(cpu.cpu));
    // Single-pass readers must not let a wide retirement cycle consume part
    // of the next phase. Bound admission at each warmup/measurement boundary.
    auto& budget = remaining.at(cpu.cpu);
    for (auto pkt_count = cpu.IN_QUEUE_SIZE - static_cast<long>(std::size(cpu.input_queue)); pkt_count > 0 && budget > 0 && !trace.eof(); --pkt_count) {
      cpu.input_queue.push_back(trace());
      --budget;
    }
  }

  return progress;
}

phase_stats do_phase(const phase_info& phase, environment& env, std::vector<tracereader>& traces, champsim::chrono::clock& global_clock,
                     const simulation_knobs& knobs)
{
  auto operables = env.operable_view();
  auto [phase_name, is_warmup, length, trace_index, trace_names] = phase;

  // Initialize phase
  env.reset_coherence_stats();
  for (champsim::operable& op : operables) {
    op.warmup = is_warmup;
    op.begin_phase();
  }

  // The environment owns a fixed component set throughout a phase.
  const auto cpus = env.cpu_view();
  auto cycle_operables = operables;
  constexpr auto unbounded = std::numeric_limits<long long>::max();
  std::vector<long long> remaining(cpus.size(), unbounded);
  for (const O3_CPU& cpu : cpus)
    if (traces.at(trace_index.at(cpu.cpu)).single_pass())
      remaining.at(cpu.cpu) = length;

  const auto time_quantum = std::accumulate(std::cbegin(operables), std::cend(operables), champsim::chrono::clock::duration::max(),
                                            [](const auto acc, const operable& y) { return std::min(acc, y.clock_period); });

  bool livelock_trigger{false};
  const uint64_t livelock_period{knobs.livelock_period};
  uint64_t livelock_timer{0};
  //                                   die | critical | warning
  std::vector<double> livelock_threshold{0.01, 0.02, 0.05};
  std::vector<uint64_t> livelock_instr(std::size(cpus), 0);

  // Perform phase
  int stalled_cycle{0};
  std::vector<bool> phase_complete(std::size(cpus), false);
  auto next_phase_complete = phase_complete;
  while (!std::accumulate(std::begin(phase_complete), std::end(phase_complete), true, std::logical_and{})) {
    next_phase_complete = phase_complete;
    global_clock.tick(time_quantum);

    // Restore canonical order before sorting: retaining last cycle's sorted
    // order changes how equal-time operables are visited.
    std::copy(std::begin(operables), std::end(operables), std::begin(cycle_operables));
    auto progress = do_cycle(cycle_operables, cpus, traces, trace_index, remaining, global_clock);

    if (progress == 0) {
      ++stalled_cycle;
    } else {
      stalled_cycle = 0;
    }

    // Livelock detect, every livelock_period cycles, check progress and alert the user
    livelock_timer++;
    if (livelock_timer >= livelock_period) {
      // for each cpu
      for (O3_CPU& cpu : cpus) {
        if (phase_complete[cpu.cpu])
          continue;
        // for each threshold
        for (auto thres = std::begin(livelock_threshold); thres != std::end(livelock_threshold); thres++) {
          double livelock_ipc = std::ceil(cpu.sim_instr() - livelock_instr[cpu.cpu]) / std::ceil(livelock_period);
          if (livelock_ipc <= *thres) {
            if (std::distance(std::begin(livelock_threshold), thres) == 0) {
              livelock_trigger = true;
              fmt::print("{} CPU {} panic: IPC {:.5g} < {:.5g}\n", phase_name, cpu.cpu, livelock_ipc, *thres);
            } else if (std::distance(std::begin(livelock_threshold), thres) == 1)
              fmt::print("{} CPU {} critical: IPC {:.5g} < {:.5g}\n", phase_name, cpu.cpu, livelock_ipc, *thres);
            else
              fmt::print("{} CPU {} warning: IPC {:.5g} < {:.5g}\n", phase_name, cpu.cpu, livelock_ipc, *thres);

            break;
          }
        }
        livelock_instr[cpu.cpu] = cpu.sim_instr();
      }
      livelock_timer = 0;
    }

    if (stalled_cycle >= knobs.deadlock_cycle || livelock_trigger) {
      print_deadlock_diagnostics(operables);
      // abort() flushes nothing. With stdout a pipe or a file, as in a batch
      // job, the buffered tail of these diagnostics -- the memory backend's,
      // printed last -- would otherwise be lost.
      std::cout.flush();
      std::fflush(stdout);
      abort();
    }

    // Reader EOF only stops admission. Wait for all admitted instructions
    // on this CPU to retire without truncating the other cores' workloads.
    for (O3_CPU& cpu : cpus) {
      if (phase_complete[cpu.cpu] || cpu.sim_instr() >= length) {
        next_phase_complete[cpu.cpu] = true;
        continue;
      }
      const auto index = trace_index.at(cpu.cpu);
      if (traces.at(index).eof() && cpu.input_queue.empty() && cpu.IFETCH_BUFFER.empty() && cpu.DIB_HIT_BUFFER.empty() && cpu.DECODE_BUFFER.empty() &&
          cpu.DISPATCH_BUFFER.empty() && cpu.ROB.empty()) {
        if (length != unbounded || cpu.sim_instr() == 0)
          throw std::runtime_error{fmt::format("trace '{}' exhausted in {} on CPU {} after {} retired instructions, before the requested {}. "
                                               "Use a longer trace or reduce -w/-i.",
                                               trace_names.at(index), phase_name, cpu.cpu, cpu.sim_instr(), length == unbounded ? 1 : length)};
        next_phase_complete[cpu.cpu] = true;
      }
    }

    for (O3_CPU& cpu : cpus) {
      if (next_phase_complete[cpu.cpu] != phase_complete[cpu.cpu]) {
        for (champsim::operable& op : operables) {
          op.end_phase(cpu.cpu);
        }

        fmt::print("{} finished CPU {} instructions: {} cycles: {} cumulative IPC: {:.4g} (Simulation time: {:%H hr %M min %S sec})\n", phase_name, cpu.cpu,
                   cpu.sim_instr(), cpu.sim_cycle(), std::ceil(cpu.sim_instr()) / std::ceil(cpu.sim_cycle()), elapsed_time());
      }
    }

    phase_complete = next_phase_complete;
  }

  for (O3_CPU& cpu : cpus) {
    fmt::print("{} complete CPU {} instructions: {} cycles: {} cumulative IPC: {:.4g} (Simulation time: {:%H hr %M min %S sec})\n", phase_name, cpu.cpu,
               cpu.sim_instr(), cpu.sim_cycle(), std::ceil(cpu.sim_instr()) / std::ceil(cpu.sim_cycle()), elapsed_time());
  }

  phase_stats stats;
  stats.name = phase.name;

  for (std::size_t i = 0; i < std::size(trace_index); ++i) {
    stats.trace_names.push_back(trace_names.at(trace_index.at(i)));
  }

  std::transform(std::begin(cpus), std::end(cpus), std::back_inserter(stats.sim_cpu_stats), [](const O3_CPU& cpu) { return cpu.sim_stats; });
  std::transform(std::begin(cpus), std::end(cpus), std::back_inserter(stats.roi_cpu_stats), [](const O3_CPU& cpu) { return cpu.roi_stats; });

  auto caches = env.cache_view();
  std::transform(std::begin(caches), std::end(caches), std::back_inserter(stats.sim_cache_stats), [](const CACHE& cache) { return cache.sim_stats; });
  std::transform(std::begin(caches), std::end(caches), std::back_inserter(stats.roi_cache_stats), [](const CACHE& cache) { return cache.roi_stats; });

  auto memory_stats = env.memory_view().statistics();
  stats.sim_dram_stats = std::move(memory_stats.sim_dram);
  stats.roi_dram_stats = std::move(memory_stats.roi_dram);
  stats.sim_ramulator2 = std::move(memory_stats.sim_ramulator2);
  stats.roi_ramulator2 = std::move(memory_stats.roi_ramulator2);
  stats.sim_numa = std::move(memory_stats.sim_numa);
  stats.roi_numa = std::move(memory_stats.roi_numa);
  stats.coherence = env.coherence_snapshot();

  return stats;
}

// simulation entry point
std::vector<phase_stats> main(environment& env, std::vector<phase_info>& phases, std::vector<tracereader>& traces, const simulation_knobs& knobs)
{
  for (champsim::operable& op : env.operable_view()) {
    op.initialize();
  }

  champsim::chrono::clock global_clock;
  std::vector<phase_stats> results;
  bool warmed = false;
  for (auto phase : phases) {
    if (warmed && !phase.is_warmup && knobs.partial_warmup()) {
      if (knobs.warmup_set_lru) {
        CACHE::retain_warmup_by_set(env.cache_view(), knobs);
      } else {
        for (CACHE& cache : env.cache_view())
          cache.retain_warmup_lines(knobs.warmup_retention_pct, knobs.warmup_pte_retention_pct, knobs.warmup_data_by_cpu, knobs.warmup_keep_recent);
      }
    }
    warmed = phase.is_warmup && phase.length > 0;
    // call event listeners
    handle_event<Event::BEGIN_PHASE>(phase.is_warmup);
    // handle_begin_phase(0, phase.is_warmup);

    auto stats = do_phase(phase, env, traces, global_clock, knobs);
    if (!phase.is_warmup) {
      results.push_back(stats);
    }
  }

  env.memory_view().finalize();
  return results;
}
} // namespace champsim
