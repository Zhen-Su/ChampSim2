#ifndef CHAMPSIM_COHERENCE_STATS_H
#define CHAMPSIM_COHERENCE_STATS_H

#include <array>
#include <cstdint>
#include <utility>

namespace champsim
{
// One snapshot per phase for the shared coherence model, not one per core.
struct coherence_statistics {
  uint64_t read_requests = 0, exclusive_requests = 0, upgrades = 0;
  uint64_t invalidations = 0, acknowledgements = 0, transfers = 0;
  uint64_t ownership_changes = 0, false_sharing_candidates = 0, remote_transfers = 0;
  uint64_t control_bytes = 0, data_bytes = 0, remote_bytes = 0;
  uint64_t service_ps = 0, queue_delay_ps = 0, line_wait_ps = 0;
  uint64_t combined_stores = 0;
  uint64_t interlocked_forwards = 0, forward_wait_ps = 0;

  // Keep the three output formats in sync, including counters with no events.
  std::array<std::pair<const char*, uint64_t>, 18> counters() const
  {
    return {{{"read_requests", read_requests},
             {"exclusive_requests", exclusive_requests},
             {"upgrades", upgrades},
             {"invalidations", invalidations},
             {"acknowledgements", acknowledgements},
             {"transfers", transfers},
             {"ownership_changes", ownership_changes},
             {"false_sharing_candidates", false_sharing_candidates},
             {"remote_transfers", remote_transfers},
             {"control_bytes", control_bytes},
             {"data_bytes", data_bytes},
             {"remote_bytes", remote_bytes},
             {"service_ps", service_ps},
             {"queue_delay_ps", queue_delay_ps},
             {"combined_stores", combined_stores},
             {"interlocked_forwards", interlocked_forwards},
             {"forward_wait_ps", forward_wait_ps},
             {"line_wait_ps", line_wait_ps}}};
  }
};
} // namespace champsim

#endif
