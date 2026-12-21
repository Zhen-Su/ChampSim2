#include "numa_stats.h"

#include <algorithm>
#include <array>
#include <limits>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>

namespace
{
void append_channels(std::vector<dram_stats>& total, std::vector<dram_stats>& channels, std::size_t index)
{
  if (channels.empty())
    return;

  const auto prefix = "Node " + std::to_string(index) + " ";
  if (std::any_of(total.begin(), total.end(), [&](const auto& channel) { return channel.name.compare(0, prefix.size(), prefix) == 0; }))
    throw std::logic_error{"duplicate NUMA DRAM node " + std::to_string(index)};

  for (std::size_t i = 0; i < channels.size(); ++i) {
    auto& channel = channels[i];
    channel.name = prefix + (channel.name.empty() ? "Channel " + std::to_string(i) : channel.name);
    total.push_back(std::move(channel));
  }
}

void append_native(std::optional<champsim::ramulator2_statistics>& result, std::optional<champsim::ramulator2_statistics>& node, std::size_t index)
{
  if (!node)
    return;

  using stats = champsim::ramulator2_statistics;
  const auto label = "node" + std::to_string(index);
  auto& total = result ? *result : result.emplace();
  auto& yaml = total.native.yaml;
  if (yaml.find(label + ":") == 0 || yaml.find("\n" + label + ":") != std::string::npos)
    throw std::logic_error{"duplicate NUMA Ramulator2 statistics for " + label};

  // Controller-local counters, including gauges at the same instant, add
  // across nodes. Raw native data also contain strings and ratios, so keep
  // their exact types and paths under a per-node namespace instead.
  constexpr std::array counters{&stats::accepted_reads,      &stats::accepted_writes,       &stats::completed_reads,       &stats::completed_writes,
                                &stats::accepted_fragments,  &stats::completed_fragments,   &stats::rejected_submissions,  &stats::out_of_range_prefetches,
                                &stats::outstanding_parents, &stats::outstanding_fragments, &stats::total_read_latency_ps, &stats::read_latency_samples};
  for (auto field : counters) {
    if ((*node).*field > std::numeric_limits<uint64_t>::max() - total.*field)
      throw std::overflow_error{"NUMA Ramulator2 counter overflow at " + label};
  }
  std::set<std::vector<std::string>> paths;
  for (const auto& value : node->native.values) {
    if (value.path.empty() || !paths.insert(value.path).second)
      throw std::logic_error{"empty or duplicate Ramulator2 statistic path at " + label};
  }

  for (auto field : counters)
    total.*field += (*node).*field;
  for (auto& value : node->native.values) {
    value.path.insert(value.path.begin(), label);
    total.native.values.push_back(std::move(value));
  }

  // A backend may omit the final newline or have no native counters.
  yaml += label + (node->native.yaml.empty() ? ": {}\n" : ":\n");
  std::istringstream lines(node->native.yaml);
  for (std::string line; std::getline(lines, line);)
    yaml += "  " + line + "\n";
}
} // namespace

void champsim::append_numa_node(memory_statistics& total, memory_statistics node, std::size_t index)
{
  append_channels(total.sim_dram, node.sim_dram, index);
  append_channels(total.roi_dram, node.roi_dram, index);
  append_native(total.sim_ramulator2, node.sim_ramulator2, index);
  append_native(total.roi_ramulator2, node.roi_ramulator2, index);
}
