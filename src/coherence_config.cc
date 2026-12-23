#include "coherence_config.h"

#include <stdexcept>
#include <string>
#include <utility>

#include "defs.h"
#include "numa_topology.h"
#include "runtime_config.h"

champsim::coherence_config::coherence_config(const runtime_config& cfg, std::size_t cpu_count)
    : enabled(cfg.value<bool>("coherence.enabled", false)), bandwidth_mbps(cfg.value<uint32_t>("coherence.bandwidth_mbps", 0)),
      store_merge_limit(cfg.positive_value<uint32_t>("coherence.store_merge_limit", 1)),
      snoop_interlock(cfg.value<bool>("coherence.snoop_interlock", false)),
      remote_forward_recovery_ns(cfg.value<uint32_t>("coherence.remote_forward_recovery_ns", 0))
{
  std::size_t nodes = 1;
  if (cfg.value<bool>("numa.enabled", false)) {
    // Only the topology is needed. No page is placed by the coherence model.
    numa_topology topology{cfg, cpu_count, defs::page_size};
    nodes = topology.nodes;
    cpu_to_node = std::move(topology.cpu_to_node);
  } else {
    if (cpu_count == 0 || cpu_count > 255)
      throw std::runtime_error{"runtime config: coherence requires 1 to 255 CPUs"};
    cpu_to_node.assign(cpu_count, 0);
  }

  // A one-node matrix supplied via --set is parsed as an integer.
  constexpr auto key = "coherence.handoff_ns";
  const auto matrix = cfg.holds<int64_t>(key) ? std::to_string(cfg.value<uint64_t>(key, 0)) : cfg.value<std::string>(key, "");
  if (matrix.empty())
    handoff_ns.assign(nodes, std::vector<uint64_t>(nodes, 50));
  else
    handoff_ns = parse_node_latencies(key, matrix, nodes);
}
