#include "numa_topology.h"

#include <charconv>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>

#include "defs.h"
#include "runtime_config.h"

namespace
{
constexpr uint64_t max_latency_ns = 1'000'000;

// SplitMix64 finalizer. Unsigned wraparound is deliberate. Using a fixed
// integer mapping avoids platform-specific random distribution algorithms.
uint64_t mix(uint64_t value)
{
  value = (value ^ (value >> 30)) * 0xbf58476d1ce4e5b9ULL;
  value = (value ^ (value >> 27)) * 0x94d049bb133111ebULL;
  return value ^ (value >> 31);
}

// The runtime configuration store holds scalar values. A CPU list uses
// commas, and rows of the latency matrix are separated by semicolons.
std::string_view field(std::string_view& rest, char delimiter, bool last, const char* key)
{
  const auto end = rest.find(delimiter);
  if (last != (end == std::string_view::npos))
    throw std::runtime_error{std::string{"runtime config: wrong number of entries in "} + key};

  const auto value = rest.substr(0, end);
  if (!last)
    rest.remove_prefix(end + 1);
  return value;
}

uint64_t number(std::string_view value, uint64_t maximum, const char* key)
{
  const auto first = value.find_first_not_of(" \t");
  if (first != std::string_view::npos) {
    const auto* end = value.data() + value.find_last_not_of(" \t") + 1;
    uint64_t parsed{};
    const auto result = std::from_chars(value.data() + first, end, parsed);
    if (result.ec == std::errc{} && result.ptr == end && parsed <= maximum)
      return parsed;
  }
  throw std::runtime_error{std::string{"runtime config: "} + key + " expects integers in [0, " + std::to_string(maximum) + "]"};
}
} // namespace

std::vector<std::vector<uint64_t>> champsim::parse_node_latencies(const char* key, std::string_view text, std::size_t nodes)
{
  if (nodes == 0 || nodes > 64)
    throw std::runtime_error{"runtime config: numa.nodes must be between 1 and 64"};
  std::vector<std::vector<uint64_t>> values(nodes, std::vector<uint64_t>(nodes));
  for (std::size_t from = 0; from < nodes; ++from) {
    auto row = field(text, ';', from + 1 == nodes, key);
    for (std::size_t to = 0; to < nodes; ++to)
      values[from][to] = number(field(row, ',', to + 1 == nodes, key), max_latency_ns, key);
  }
  return values;
}

champsim::numa_topology::numa_topology(const runtime_config& cfg, std::size_t cpu_count, uint64_t bytes_per_node)
    : nodes(cfg.positive_value<std::size_t>("numa.nodes", 2)), jitter_window_cycles(cfg.positive_value<uint64_t>("numa.jitter_window_cycles", 1024)),
      jitter_seed(cfg.value<uint64_t>("numa.jitter_seed", 0)), controller_latency_ns(cfg.value<uint64_t>("numa.controller_latency_ns", 0)),
      bandwidth_mbps(cfg.value<uint32_t>("numa.bandwidth_mbps", 0)),
      queue_size(cfg.positive_value<std::size_t>("numa.queue_size", 64)), fixed_node(cfg.value<std::size_t>("numa.fixed_node", 0)), capacity(bytes_per_node)
{
  if (nodes > 64)
    throw std::runtime_error{"runtime config: numa.nodes must be at most 64"};
  if (controller_latency_ns > max_latency_ns)
    throw std::runtime_error{"runtime config: numa.controller_latency_ns must be at most 1000000"};
  if (cpu_count == 0 || cpu_count > 255)
    throw std::runtime_error{"runtime config: NUMA requires 1 to 255 CPUs"};
  if (queue_size > 1'048'576)
    throw std::runtime_error{"runtime config: numa.queue_size must be at most 1048576"};
  if (fixed_node >= nodes)
    throw std::runtime_error{"runtime config: numa.fixed_node must be smaller than numa.nodes"};
  // The VM and memory backend represent total capacity as signed bytes.
  if (capacity == 0 || capacity % defs::page_size != 0 || capacity > static_cast<uint64_t>(std::numeric_limits<int64_t>::max()) / nodes)
    throw std::runtime_error{"runtime config: NUMA requires a positive page-aligned capacity per node and a representable total capacity"};

  const auto name = cfg.value<std::string>("numa.memory_policy", "first_touch");
  if (name == "first_touch")
    placement = policy::first_touch;
  else if (name == "fixed")
    placement = policy::fixed;
  else if (name == "interleave")
    placement = policy::interleave;
  else if (name == "contiguous")
    placement = policy::contiguous;
  else
    throw std::runtime_error{"runtime config: numa.memory_policy must be first_touch, fixed, interleave or contiguous"};
  next_frame.resize(nodes);

  // A single --set numa.cpu_to_node=0 is parsed as an integer by the CLI.
  constexpr auto cpus = "numa.cpu_to_node";
  const auto mapping = cfg.holds<int64_t>(cpus) ? std::to_string(cfg.value<uint64_t>(cpus, 0)) : cfg.value<std::string>(cpus, "");
  std::string_view entries{mapping};
  for (std::size_t cpu = 0; cpu < cpu_count; ++cpu) {
    const auto node = mapping.empty() ? cpu % nodes : number(field(entries, ',', cpu + 1 == cpu_count, cpus), nodes - 1, cpus);
    cpu_to_node.push_back(static_cast<std::size_t>(node));
  }

  const auto remote = cfg.value<uint64_t>("numa.remote_latency_ns", 0);
  if (remote > max_latency_ns)
    throw std::runtime_error{"runtime config: numa.remote_latency_ns must be at most 1000000"};
  constexpr auto matrix = "numa.extra_latency_ns";
  const auto latencies = cfg.value<std::string>(matrix, "");
  if (latencies.empty()) {
    extra_latency_ns.assign(nodes, std::vector<uint64_t>(nodes, remote));
    for (std::size_t node = 0; node < nodes; ++node)
      extra_latency_ns[node][node] = 0;
  } else {
    extra_latency_ns = parse_node_latencies(matrix, latencies, nodes);
    for (std::size_t node = 0; node < nodes; ++node) {
      if (extra_latency_ns[node][node] != 0)
        throw std::runtime_error{"runtime config: numa.extra_latency_ns must have a zero diagonal"};
    }
  }

  constexpr auto jitter = "numa.latency_jitter_ns";
  const auto amplitudes = cfg.value<std::string>(jitter, "");
  if (!amplitudes.empty()) {
    latency_jitter_ns = parse_node_latencies(jitter, amplitudes, nodes);
    for (std::size_t source = 0; source < nodes; ++source)
      for (std::size_t home = 0; home < nodes; ++home)
        if (latency_jitter_ns[source][home] > extra_latency_ns[source][home])
          throw std::runtime_error{"runtime config: numa.latency_jitter_ns must not exceed the extra latency of each path (zero diagonal)"};
  }
}

uint64_t champsim::numa_topology::path_latency_ns(std::size_t source, std::size_t home, uint64_t memory_cycles) const
{
  const auto base = extra_latency_ns.at(source).at(home);
  const auto amplitude = latency_jitter_ns.empty() ? 0 : latency_jitter_ns[source][home];
  if (amplitude == 0)
    return base;

  constexpr uint64_t stride = 0x9e3779b97f4a7c15ULL;
  const auto path = source * 64 + home; // Node IDs are in [0, 63].
  const auto key = mix(jitter_seed + stride * (path + 1));
  const auto window = memory_cycles / jitter_window_cycles;
  const auto sample = mix(key + stride * (window + 1));
  return base - amplitude + sample % (2 * amplitude + 1);
}

std::pair<std::size_t, uint64_t> champsim::numa_topology::locate(std::size_t source_node, uint64_t physical_address)
{
  if (source_node >= nodes)
    throw std::out_of_range{"NUMA source node is outside the topology"};
  if (physical_address >= capacity * nodes)
    throw std::out_of_range{"NUMA physical address exceeds total memory capacity"};

  if (placement == policy::contiguous)
    return {static_cast<std::size_t>(physical_address / capacity), physical_address % capacity};

  const auto page = physical_address / defs::page_size;
  const auto offset = physical_address % defs::page_size;
  if (placement == policy::interleave)
    return {static_cast<std::size_t>(page % nodes), (page / nodes) * defs::page_size + offset};

  // Assign a compact, unique local frame. With a bounded global PA and one
  // entry per page, an unassigned page always has room in at least one node.
  auto [it, inserted] = page_map.try_emplace(page);
  if (inserted) {
    auto node = placement == policy::fixed ? fixed_node : source_node;
    while (next_frame[node] == capacity / defs::page_size)
      node = (node + 1) % nodes;
    it->second = {node, next_frame[node]++};
  }
  const auto [home, frame] = it->second;
  return {home, frame * defs::page_size + offset};
}
