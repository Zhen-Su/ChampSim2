#ifndef CHAMPSIM_COHERENCE_H
#define CHAMPSIM_COHERENCE_H

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <unordered_map>
#include <vector>

#include "address.h"
#include "chrono.h"
#include "coherence_config.h"
#include "coherence_stats.h"

namespace champsim
{
enum class coherence_level : uint8_t { l1d = 1, l2 = 2 };

// This state follows a translated L1D tag across cache and channel retries.
struct coherence_request {
  uint64_t ticket = 0;
  chrono::clock::time_point time{};
  bool granted = false;
  bool transfer = false;
};

class coherence_directory
{
  using time_point = chrono::clock::time_point;
  using duration = chrono::picoseconds;
  struct copy {
    std::size_t cpu;
    unsigned levels;
  };
  struct entry {
    std::vector<copy> sharers;
    std::optional<std::size_t> owner;
    bool exclusive = false;
    uint8_t offset = 0, width = 0;
    uint64_t head = 1, next = 1;
    time_point invalidating_until{};
    bool present(std::size_t cpu) const;
    bool idle() const { return head == next && sharers.empty(); }
  };

  coherence_config config;
  std::unordered_map<uint64_t, entry> lines;
  using reservations = std::map<time_point, time_point>;
  std::vector<std::vector<reservations>> links;
  coherence_statistics stats;
  duration serialization(uint64_t bytes) const;
  time_point send(std::size_t from, std::size_t to, time_point now, time_point earliest, uint64_t bytes);

public:
  explicit coherence_directory(coherence_config cfg);
  void install(address pa, std::size_t cpu, coherence_level level);
  void evict(address pa, std::size_t cpu, coherence_level level);

  // Each line has one FIFO covering tag checks through the actual fill or
  // accepted hit. Other lines can progress while the owner or ACKs respond.
  bool ready(coherence_request& req, address pa, std::size_t cpu, bool write, uint8_t width, time_point now, bool warmup);
  void complete(address pa);
  [[nodiscard]] uint32_t store_merge_limit() const { return config.store_merge_limit; }
  void note_combined_store() { ++stats.combined_stores; }
  [[nodiscard]] bool snoop_interlock() const { return config.snoop_interlock; }
  time_point forward_ready(address pa, std::size_t cpu, time_point earliest);

  void reset_stats() { stats = {}; }
  [[nodiscard]] coherence_statistics statistics() const { return stats; }
  [[nodiscard]] duration max_transport_delay() const;
};
} // namespace champsim
#endif
