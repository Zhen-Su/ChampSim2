#include "cache_stats.h"

cache_stats operator-(cache_stats lhs, cache_stats rhs)
{
  cache_stats result;
  result.pf_requested = lhs.pf_requested - rhs.pf_requested;
  result.pf_issued = lhs.pf_issued - rhs.pf_issued;
  result.pf_useful = lhs.pf_useful - rhs.pf_useful;
  result.pf_useless = lhs.pf_useless - rhs.pf_useless;
  result.pf_fill = lhs.pf_fill - rhs.pf_fill;

  result.hits = lhs.hits - rhs.hits;
  result.misses = lhs.misses - rhs.misses;

  result.total_miss_latency_cycles = lhs.total_miss_latency_cycles - rhs.total_miss_latency_cycles;
  result.background_attempts = lhs.background_attempts - rhs.background_attempts;
  result.background_evictions = lhs.background_evictions - rhs.background_evictions;
  // Snapshot differences describe a new interval. Subtracting the gauges
  // would underflow when occupancy drops due to evictions.
  result.capacity_lines = lhs.capacity_lines;
  result.start_occupancy = rhs.capacity_lines == 0 ? lhs.start_occupancy : rhs.end_occupancy;
  result.end_occupancy = lhs.end_occupancy;
  return result;
}
