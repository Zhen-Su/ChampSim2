#ifndef CHAMPSIM_NUMA_TOPOLOGY_H
#define CHAMPSIM_NUMA_TOPOLOGY_H

#include <cstddef>
#include <cstdint>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace champsim
{
class runtime_config;

// Memory routing and coherence share the same row format and value range.
// The caller determines the default latency and the meaning of the diagonal.
std::vector<std::vector<uint64_t>> parse_node_latencies(const char* key, std::string_view text, std::size_t nodes);

struct numa_topology {
  std::size_t nodes;
  std::vector<std::size_t> cpu_to_node;
  std::vector<std::vector<uint64_t>> extra_latency_ns;
  std::vector<std::vector<uint64_t>> latency_jitter_ns;
  uint64_t jitter_window_cycles;
  uint64_t jitter_seed;
  uint64_t controller_latency_ns;
  uint64_t bandwidth_mbps;
  std::size_t queue_size;

  numa_topology(const runtime_config& cfg, std::size_t cpu_count, uint64_t bytes_per_node);

  // Sample by directed path and phase-relative memory clock, independently
  // of request order, retries and activity on other paths.
  [[nodiscard]] uint64_t path_latency_ns(std::size_t source, std::size_t home, uint64_t memory_cycles) const;

  // Returns the home node and byte address local to that node. The first
  // request reaching memory can place a page. Later requests, including those
  // from other CPUs or phases, always use the same mapping.
  [[nodiscard]] std::pair<std::size_t, uint64_t> locate(std::size_t source_node, uint64_t physical_address);

private:
  enum class policy { first_touch, fixed, interleave, contiguous };
  policy placement;
  std::size_t fixed_node;
  uint64_t capacity;
  std::vector<uint64_t> next_frame;
  std::unordered_map<uint64_t, std::pair<std::size_t, uint64_t>> page_map;
};
} // namespace champsim
#endif
