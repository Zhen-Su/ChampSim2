#ifndef CACHE_STATS_H
#define CACHE_STATS_H

#include <cstdint>
#include <string>
#include <type_traits>
#include <utility>

#include "channel.h"
#include "event_counter.h"

struct cache_stats {
  std::string name;
  // prefetch stats
  uint64_t pf_requested = 0;
  uint64_t pf_issued = 0;
  uint64_t pf_useful = 0;
  uint64_t pf_useless = 0;
  uint64_t pf_fill = 0;

  champsim::stats::event_counter<std::pair<access_type, std::remove_cv_t<decltype(NUM_CPUS)>>> hits = {};
  champsim::stats::event_counter<std::pair<access_type, std::remove_cv_t<decltype(NUM_CPUS)>>> misses = {};
  champsim::stats::event_counter<std::pair<access_type, std::remove_cv_t<decltype(NUM_CPUS)>>> miss_merge = {};
  champsim::stats::event_counter<std::pair<access_type, std::remove_cv_t<decltype(NUM_CPUS)>>> fill = {};

  long total_miss_latency_cycles{};
  uint64_t background_attempts = 0;
  uint64_t background_evictions = 0;

  // Phase boundary gauges in simulated slots, not cumulative traffic. Dirty
  // and page-table lines are overlapping subsets of the valid slots.
  struct occupancy_sample {
    uint64_t valid_lines = 0;
    uint64_t dirty_lines = 0;
    uint64_t pte_lines = 0;
  };
  uint64_t capacity_lines = 0;
  occupancy_sample start_occupancy{}, end_occupancy{};
};

cache_stats operator-(cache_stats lhs, cache_stats rhs);

#endif
