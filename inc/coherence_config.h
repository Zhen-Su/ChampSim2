#ifndef CHAMPSIM_COHERENCE_CONFIG_H
#define CHAMPSIM_COHERENCE_CONFIG_H

#include <cstddef>
#include <cstdint>
#include <vector>

namespace champsim
{
class runtime_config;

struct coherence_config {
  bool enabled;
  std::vector<std::size_t> cpu_to_node;
  // A transfer between two cores in one node also incurs a handoff delay.
  std::vector<std::vector<uint64_t>> handoff_ns;
  uint64_t bandwidth_mbps;
  uint32_t store_merge_limit;
  bool snoop_interlock;
  uint32_t remote_forward_recovery_ns;

  coherence_config(const runtime_config& cfg, std::size_t cpu_count);
};
} // namespace champsim
#endif
