#include "numa_memory.h"

#include <algorithm>
#include <array>
#include <deque>
#include <map>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>
#include <fmt/format.h>

#include "channel.h"
#include "defs.h"
#include "numa_stats.h"
#include "numa_topology.h"
#include "operable.h"
#include "runtime_config.h"

namespace champsim
{
namespace
{
using time_point = chrono::clock::time_point;
using request = channel::request_type;
using packet_queue = std::deque<request>;
using port = packet_queue channel::*;

struct transfer {
  port queue;
  request packet;
};

struct pending_read {
  address global;
  std::size_t source;
};

// Integrate a constant occupancy only at transitions and snapshots. Sampling
// the end of each tick avoids spurious peaks on same-tick admits and replies.
struct read_occupancy {
  uint64_t outstanding = 0, last_tick = 0;

  void account(numa_path_stats& path, uint64_t tick) const
  {
    if (outstanding != 0 && tick > last_tick) {
      path.outstanding_read_cycles += (tick - last_tick) * outstanding;
      path.read_active_cycles += tick - last_tick;
      path.peak_outstanding_reads = std::max(path.peak_outstanding_reads, outstanding);
    }
  }
};

struct memory_node {
  channel input;
  std::unique_ptr<memory_backend> dram;
  std::multimap<time_point, transfer> arrivals;
  // The LLC tracks misses in system addresses. Each controller sees compact
  // local addresses, so a reply must be translated back before leaving here.
  std::unordered_map<uint64_t, pending_read> original;
  std::unordered_set<uint64_t> pending_writes;
  std::deque<uint64_t> submitted_writes;

  explicit memory_node(const node_factory& factory) : dram(factory(&input)) {}

  std::size_t buffered() const { return arrivals.size() + input.RQ.size() + input.PQ.size() + input.WQ.size(); }
};

// A data-path timing model, not a coherence protocol. Reserve one line of
// payload bandwidth per actual LLC transaction. Charge the extra trip before
// DRAM service, so the real controller still determines contention and hits.
class numa_memory final : public memory_backend, public operable
{
  channel& upper;
  std::deque<memory_node> controllers;
  numa_topology topology;
  std::vector<std::vector<time_point>> next_free;
  chrono::picoseconds service{};
  numa_statistics counters;
  std::vector<std::vector<read_occupancy>> occupancy;
  std::optional<numa_statistics> roi;
  uint64_t capacity;
  uint64_t dropped_prefetches = 0, roi_dropped_prefetches = 0;
  std::size_t priority = 0;

  read_occupancy& settle(std::size_t source, std::size_t home)
  {
    auto& live = occupancy[source][home];
    live.account(counters.paths[source][home], counters.memory_cycles);
    live.last_tick = counters.memory_cycles;
    return live;
  }

  numa_statistics snapshot() const
  {
    auto result = counters;
    for (std::size_t source = 0; source < result.paths.size(); ++source)
      for (std::size_t home = 0; home < result.paths[source].size(); ++home)
        occupancy[source][home].account(result.paths[source][home], result.memory_cycles);
    return result;
  }

  time_point reserve(std::size_t source, std::size_t home, bool write)
  {
    auto& path = counters.paths[source][home];
    if (write) {
      ++path.writes;
      path.write_bytes += defs::block_size;
    } else {
      ++path.reads;
      path.read_bytes += defs::block_size;
    }
    if (warmup)
      return current_time;

    // The on-chip path to a controller is common to all homes. Charge it
    // once per admitted transaction, outside link and DRAM occupancy.
    const chrono::picoseconds controller{chrono::nanoseconds{topology.controller_latency_ns}};
    path.controller_latency_ps += static_cast<uint64_t>(controller.count());
    if (source == home)
      return current_time + controller;

    // Full duplex. A read's data travels home -> requester; a writeback
    // uses the opposite link. Links between unrelated pairs are independent.
    auto& link = write ? next_free[source][home] : next_free[home][source];
    const auto start = std::max(current_time, link);
    link = start + service;
    const chrono::picoseconds extra{chrono::nanoseconds{topology.path_latency_ns(source, home, counters.memory_cycles)}};
    const auto latency_ps = static_cast<uint64_t>(extra.count());
    path.extra_latency_ps += latency_ps;
    path.min_extra_latency_ps = path.reads + path.writes == 1 ? latency_ps : std::min(path.min_extra_latency_ps, latency_ps);
    path.max_extra_latency_ps = std::max(path.max_extra_latency_ps, latency_ps);
    path.serialization_ps += static_cast<uint64_t>(service.count());
    path.queue_delay_ps += static_cast<uint64_t>((start - current_time).count());
    return link + extra + controller;
  }

  bool admit(request& packet, port queue, bool& full)
  {
    const auto global = packet.address.to<uint64_t>();
    if (global >= capacity && packet.type == access_type::PREFETCH) {
      // next_line may cross the end of physical RAM. Never let a speculative
      // request allocate a nonexistent frame or strand a waiting cache.
      ++dropped_prefetches;
      if (packet.response_requested)
        upper.returned.emplace_back(packet);
      return true;
    }
    const auto source = topology.cpu_to_node.at(packet.cpu);
    const auto [home, local] = topology.locate(source, global);
    auto& node = controllers[home];
    const auto line = local / defs::block_size;
    const bool write = queue == &channel::WQ;
    const bool reply = !write && packet.response_requested;
    if (node.buffered() >= topology.queue_size) {
      full = true;
      return false;
    }
    // Retain dependencies until the controller actually consumes the WQ
    // entry. A faster remote path must not pass a stalled dirty eviction.
    if (node.pending_writes.count(line) || node.original.count(line))
      return false;

    if (reply) {
      node.original.emplace(line, pending_read{packet.address, source});
      ++settle(source, home).outstanding;
    }
    if (write)
      node.pending_writes.insert(line);
    const auto ready = reserve(source, home, write);
    packet.address = address{local};
    node.arrivals.emplace(ready, transfer{queue, std::move(packet)});
    return true;
  }

  long advance(std::size_t home)
  {
    auto& node = controllers[home];
    long progress = 0;
    while (!node.arrivals.empty() && node.arrivals.begin()->first <= current_time) {
      auto event = node.arrivals.extract(node.arrivals.begin());
      auto& item = event.mapped();
      if (item.queue == &channel::WQ)
        node.submitted_writes.push_back(item.packet.address.to<uint64_t>() / defs::block_size);
      (node.input.*item.queue).push_back(std::move(item.packet));
      ++progress;
    }
    progress += node.dram->clocked_component()._operate();
    while (node.submitted_writes.size() > node.input.WQ.size()) {
      node.pending_writes.erase(node.submitted_writes.front());
      node.submitted_writes.pop_front();
      ++progress;
    }
    for (auto& response : node.input.returned) {
      const auto line = response.address.to<uint64_t>() / defs::block_size;
      auto original = node.original.extract(line);
      if (original.empty())
        throw std::logic_error{"NUMA controller replied without an outstanding read"};
      --settle(original.mapped().source, home).outstanding;
      response.address = original.mapped().global;
      upper.returned.push_back(std::move(response));
      ++progress;
    }
    node.input.returned.clear();
    return progress;
  }

public:
  numa_memory(const runtime_config& cfg, channel& upstream, std::size_t cpu_count, const node_factory& factory)
      : upper(upstream), topology(cfg, cpu_count, static_cast<uint64_t>(controllers.emplace_back(factory).dram->size().count())),
        next_free(topology.nodes, std::vector<time_point>(topology.nodes)), occupancy(topology.nodes, std::vector<read_occupancy>(topology.nodes))
  {
    const auto& first = controllers.front().dram;
    clock_period = first->clocked_component().clock_period;
    capacity = static_cast<uint64_t>(first->size().count()) * topology.nodes;
    if (clock_period <= chrono::picoseconds::zero())
      throw std::runtime_error{"NUMA requires a positive memory clock period"};
    for (std::size_t i = 1; i < topology.nodes; ++i) {
      const auto& other = controllers.emplace_back(factory).dram;
      if (other->clocked_component().clock_period != clock_period || other->size() != first->size())
        throw std::runtime_error{"NUMA requires identical memory node capacity and frequency"};
    }
    if (topology.bandwidth_mbps) {
      // 1 decimal MB/s = 1 byte per 10^6 ps. Round up to a whole ps.
      service = chrono::picoseconds{(defs::block_size * 1'000'000ULL + topology.bandwidth_mbps - 1) / topology.bandwidth_mbps};
    }
  }

  operable& clocked_component() override { return *this; }
  data::bytes size() const override { return data::bytes{static_cast<data::bytes::rep>(capacity)}; }
  std::string_view name() const override { return controllers.front().dram->name(); }
  std::optional<ramulator2_config_record> config_record() const override { return controllers.front().dram->config_record(); }

  chrono::picoseconds max_transport_delay() const override
  {
    uint64_t worst_ns = 0;
    for (std::size_t source = 0; source < topology.nodes; ++source) {
      for (std::size_t home = 0; home < topology.nodes; ++home) {
        const auto amplitude = topology.latency_jitter_ns.empty() ? 0 : topology.latency_jitter_ns[source][home];
        worst_ns = std::max(worst_ns, topology.extra_latency_ns[source][home] + amplitude);
      }
    }
    return chrono::nanoseconds{worst_ns + topology.controller_latency_ns} + service + clock_period;
  }

  memory_statistics statistics() const override
  {
    memory_statistics result;
    result.sim_numa = snapshot();
    result.roi_numa = roi;
    for (std::size_t i = 0; i < controllers.size(); ++i)
      append_numa_node(result, controllers[i].dram->statistics(), i);
    if (result.sim_ramulator2)
      result.sim_ramulator2->out_of_range_prefetches += dropped_prefetches;
    if (result.roi_ramulator2)
      result.roi_ramulator2->out_of_range_prefetches += roi_dropped_prefetches;
    return result;
  }

  void initialize() override
  {
    for (auto& node : controllers)
      node.dram->clocked_component().initialize();
  }

  void begin_phase() override
  {
    counters = {};
    dropped_prefetches = roi_dropped_prefetches = 0;
    counters.paths.assign(topology.nodes, std::vector<numa_path_stats>(topology.nodes));
    // Keep the live gauges for requests admitted before the phase boundary.
    for (auto& row : occupancy)
      for (auto& live : row)
        live.last_tick = 0;
    roi.reset();
    upper.sim_stats = {};
    upper.roi_stats = {};
    for (auto& node : controllers) {
      auto& op = node.dram->clocked_component();
      op.warmup = warmup;
      op.begin_phase();
    }
  }

  void end_phase(unsigned cpu) override
  {
    roi = snapshot();
    roi_dropped_prefetches = dropped_prefetches;
    for (auto& node : controllers)
      node.dram->clocked_component().end_phase(cpu);
  }

  long operate() override
  {
    long progress = 0;
    bool full = false;
    // Rotate priority *on admission* so a single free slot cannot always
    // go to reads, even when the link drains every third tick.
    constexpr std::array ports{&channel::RQ, &channel::PQ, &channel::WQ};
    const auto first = priority;
    for (std::size_t i = 0; i < ports.size(); ++i) {
      const auto index = (first + i) % ports.size();
      const auto queue = ports[index];
      auto& packets = upper.*queue;
      while (!packets.empty()) {
        if (!admit(packets.front(), queue, full))
          break;
        priority = (index + 1) % ports.size();
        packets.pop_front();
        ++progress;
      }
    }
    counters.queue_full_cycles += full;
    for (std::size_t home = 0; home < controllers.size(); ++home)
      progress += advance(home);
    ++counters.memory_cycles;
    return progress;
  }

  void finalize() override
  {
    for (auto& node : controllers)
      node.dram->finalize();
  }

  void print_deadlock() override
  {
    for (std::size_t i = 0; i < controllers.size(); ++i) {
      auto& node = controllers[i];
      fmt::print("NUMA node {}: {} buffered, {} awaiting response\n", i, node.buffered(), node.original.size());
      node.dram->clocked_component().print_deadlock();
    }
  }
};
} // namespace

std::unique_ptr<memory_backend> make_numa_memory(const runtime_config& cfg, channel& upstream, std::size_t cpu_count, const node_factory& factory)
{
  return std::make_unique<numa_memory>(cfg, upstream, cpu_count, factory);
}
} // namespace champsim
