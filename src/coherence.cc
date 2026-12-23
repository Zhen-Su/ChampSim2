#include "coherence.h"

#include <algorithm>
#include <utility>

#include "defs.h"

namespace champsim
{
namespace
{
constexpr uint64_t control_size = 8;
uint64_t key(address pa) { return pa.to<uint64_t>() / defs::block_size; }
} // namespace

coherence_directory::coherence_directory(coherence_config cfg)
    : config(std::move(cfg)), links(config.handoff_ns.size(), std::vector<reservations>(config.handoff_ns.size()))
{
}

bool coherence_directory::entry::present(std::size_t cpu) const
{
  return std::any_of(sharers.begin(), sharers.end(), [cpu](const auto& s) { return s.cpu == cpu; });
}

void coherence_directory::install(address pa, std::size_t cpu, coherence_level level)
{
  auto& line = lines[key(pa)];
  auto it = std::find_if(line.sharers.begin(), line.sharers.end(), [cpu](const auto& s) { return s.cpu == cpu; });
  if (it == line.sharers.end())
    line.sharers.push_back({cpu, static_cast<unsigned>(level)});
  else
    it->levels |= static_cast<unsigned>(level);
  if (line.owner != cpu)
    line.exclusive = false;
}

void coherence_directory::evict(address pa, std::size_t cpu, coherence_level level)
{
  auto pos = lines.find(key(pa));
  if (pos == lines.end())
    return;
  auto& line = pos->second;
  auto it = std::find_if(line.sharers.begin(), line.sharers.end(), [cpu](const auto& s) { return s.cpu == cpu; });
  if (it != line.sharers.end()) {
    it->levels &= ~static_cast<unsigned>(level);
    if (it->levels == 0) {
      line.sharers.erase(it);
      if (line.owner == cpu && line.head == line.next) {
        line.owner.reset();
        line.exclusive = false;
      }
    }
  }
  if (line.idle())
    lines.erase(pos);
}

auto coherence_directory::serialization(uint64_t bytes) const -> duration
{
  // Decimal MB/s. Zero requests an uncontended link.
  const auto rate = config.bandwidth_mbps;
  return duration{rate ? (bytes * 1'000'000 + rate - 1) / rate : 0};
}

auto coherence_directory::send(std::size_t from, std::size_t to, time_point now, time_point earliest, uint64_t bytes) -> time_point
{
  if (from != to)
    stats.remote_bytes += bytes;
  if (config.bandwidth_mbps == 0)
    return earliest;

  // A future reply must not block a packet that fits before it. Retire
  // intervals against the current clock, never against the reply's ETA.
  auto& busy = links.at(from).at(to);
  while (!busy.empty() && busy.begin()->second <= now)
    busy.erase(busy.begin());
  const auto cost = serialization(bytes);
  for (const auto& [start, end] : busy) {
    if (earliest + cost <= start)
      break;
    earliest = std::max(earliest, end);
  }
  busy.emplace(earliest, earliest + cost);
  return earliest + cost;
}

auto coherence_directory::max_transport_delay() const -> duration
{
  if (config.cpu_to_node.size() < 2)
    return {};
  uint64_t worst_ns = 0;
  for (const auto& row : config.handoff_ns)
    worst_ns = std::max(worst_ns, *std::max_element(row.begin(), row.end()));
  if (config.snoop_interlock && config.handoff_ns.size() > 1)
    worst_ns += config.remote_forward_recovery_ns;
  return chrono::nanoseconds{worst_ns} + (serialization(control_size) + serialization(control_size + defs::block_size)) * (config.cpu_to_node.size() - 1);
}

bool coherence_directory::ready(coherence_request& req, address pa, std::size_t cpu, bool write, uint8_t width, time_point now, bool warmup)
{
  if (req.granted)
    return now >= req.time;

  auto& line = lines[key(pa)];
  if (req.ticket == 0) {
    req.ticket = line.next++;
    req.time = now;
  }
  if (req.ticket != line.head)
    return false;

  req.granted = true;
  if (!warmup)
    stats.line_wait_ps += (now - req.time).count();
  req.time = now;
  const bool local = line.present(cpu);
  const bool need_permission = !local || (write && (!line.exclusive || line.owner != cpu));
  if (need_permission) {
    if (write) {
      ++stats.exclusive_requests;
      if (local)
        ++stats.upgrades;
    } else {
      ++stats.read_requests;
    }
  }

  const auto node = config.cpu_to_node.at(cpu);
  duration service{};
  for (const auto& peer : line.sharers) {
    // A clean shared line without a writer uses the normal LLC path.
    const bool data = !local && line.owner == peer.cpu;
    if (peer.cpu == cpu || (!write && !data))
      continue;

    const auto other = config.cpu_to_node.at(peer.cpu);
    if (write) {
      ++stats.invalidations;
      ++stats.acknowledgements;
    }
    if (data) {
      req.transfer = true;
      ++stats.transfers;
      stats.remote_transfers += node != other;
      stats.data_bytes += defs::block_size;
    }

    // An exclusive request doubles as the invalidation. The reply can
    // carry both the acknowledgement and the data. Charge one handoff
    // per peer; independent links and different peers proceed in parallel.
    const auto reply_bytes = (write ? control_size : 0) + (data ? defs::block_size : 0);
    stats.control_bytes += control_size + (write ? control_size : 0);
    if (!warmup) {
      const duration base = chrono::nanoseconds{config.handoff_ns.at(node).at(other)};
      const auto request_end = send(node, other, now, now, control_size);
      const auto reply_end = send(other, node, now, request_end + base / 2, reply_bytes);
      req.time = std::max(req.time, reply_end + base / 2);
      service = std::max(service, base + serialization(control_size) + serialization(reply_bytes));
    }
  }
  stats.service_ps += service.count();
  stats.queue_delay_ps += (req.time - now - service).count();

  if (write) {
    const auto offset = static_cast<uint8_t>(pa.to<uint64_t>() % defs::block_size);
    if (line.owner && line.owner != cpu && line.present(*line.owner)) {
      ++stats.ownership_changes;
      // Only compare the last two owners' known, in-line byte ranges.
      if (width && line.width && offset + width <= defs::block_size && line.offset + line.width <= defs::block_size
          && (offset + width <= line.offset || line.offset + line.width <= offset))
        ++stats.false_sharing_candidates;
    }
    line.owner = cpu;
    line.exclusive = true;
    line.invalidating_until = req.time;
    line.offset = offset;
    line.width = width;
  } else if (line.owner != cpu) {
    line.exclusive = false;
  }
  return now >= req.time;
}

auto coherence_directory::forward_ready(address pa, std::size_t cpu, time_point earliest) -> time_point
{
  // Model a local snoop hazard only for a holder being invalidated by
  // another writer. Do not allocate a directory entry for SQ forwarding.
  auto it = lines.find(key(pa));
  if (config.snoop_interlock && it != lines.end()) {
    const auto& line = it->second;
    if (line.invalidating_until > earliest && line.owner && line.owner != cpu && line.present(cpu)) {
      // A conflicting remote snoop may also delay restarting the local
      // forwarding path. Do not extend directory occupancy or link service.
      auto ready = line.invalidating_until;
      if (config.cpu_to_node.at(*line.owner) != config.cpu_to_node.at(cpu))
        ready += chrono::nanoseconds{config.remote_forward_recovery_ns};
      ++stats.interlocked_forwards;
      stats.forward_wait_ps += (ready - earliest).count();
      return ready;
    }
  }
  return earliest;
}

void coherence_directory::complete(address pa)
{
  auto pos = lines.find(key(pa));
  auto& line = pos->second;
  line.invalidating_until = {};
  ++line.head;
  if (line.owner && !line.present(*line.owner)) {
    line.owner.reset();
    line.exclusive = false;
  }
  if (line.idle())
    lines.erase(pos);
}
} // namespace champsim
