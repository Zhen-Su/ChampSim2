#ifndef CHAMPSIM_NUMA_STATS_H
#define CHAMPSIM_NUMA_STATS_H

#include <cstddef>

#include "memory_stats.h"

namespace champsim
{
// Append one controller's phase snapshots. Keep the router's NUMA traffic
// counters separate from the controllers' own statistics.
void append_numa_node(memory_statistics& total, memory_statistics node, std::size_t index);
} // namespace champsim

#endif
