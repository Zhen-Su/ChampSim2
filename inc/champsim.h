/*
 *    Copyright 2023 The ChampSim Contributors
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 * http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#ifndef CHAMPSIM_H
#define CHAMPSIM_H

#include <cstdint>
#include <cstdlib>
#include <exception>
#include <limits>
#include <vector>

#include "extent.h"
#include "util/bit_enum.h"
#include "util/ratio.h"

extern const std::size_t NUM_CPUS;
extern const unsigned BLOCK_SIZE;
extern const unsigned PAGE_SIZE;
extern const unsigned LOG2_BLOCK_SIZE;
extern const unsigned LOG2_PAGE_SIZE;

namespace champsim
{
struct deadlock : public std::exception {
  const uint32_t which;
  explicit deadlock(uint32_t cpu) : which(cpu) {}
};

// Simulation-level runtime knobs, settable through the runtime configuration
// store as sim.deadlock_cycle / sim.livelock_period. The defaults here are the
// values that were hardcoded in src/champsim.cc before the knobs existed.
struct simulation_knobs {
  // Consecutive no-progress cycles before the run is declared deadlocked.
  int deadlock_cycle{500};
  // Cycles between livelock IPC checks.
  uint64_t livelock_period{10000000};
  // Approximate clean-line residency across the warmup-to-ROI boundary.
  unsigned warmup_retention_pct{100};
  unsigned warmup_pte_retention_pct{100};
  std::vector<unsigned> warmup_data_by_cpu{};
  bool warmup_keep_recent{false};
  bool warmup_set_lru{false};
  uint64_t warmup_seed{0};
  [[nodiscard]] bool partial_warmup() const
  {
    for (auto pct : warmup_data_by_cpu)
      if (pct < 100)
        return true;
    return warmup_retention_pct < 100 || warmup_pte_retention_pct < 100;
  }
};

#ifdef DEBUG_PRINT
constexpr bool debug_print = true;
#else
constexpr bool debug_print = false;
#endif

template <typename Extent>
class address_slice;

namespace data
{
template <typename Rep, typename Unit>
class size;

/**
 * Convenience definitions for common data types
 */
using bytes = size<long long, std::ratio<1>>;
using kibibytes = size<long long, kibi>;
using mebibytes = size<long long, mebi>;
using gibibytes = size<long long, gibi>;
using tebibytes = size<long long, tebi>;
// using blocks = size<long long, std::ratio<BLOCK_SIZE>>;
// using pages = size<long long, std::ratio<PAGE_SIZE>>;
} // namespace data

/**
 * Convenience definitions for commmon address slices
 */
using address = address_slice<static_extent<champsim::data::bits{std::numeric_limits<uint64_t>::digits}, champsim::data::bits{}>>;
using block_number = address_slice<block_number_extent>;
using block_offset = address_slice<block_offset_extent>;
using page_number = address_slice<page_number_extent>;
using page_offset = address_slice<page_offset_extent>;

/**
 * Get the lowest possible address for which the space between it and zero is the given size.
 */
auto lowest_address_for_size(data::bytes sz) -> address;

/**
 * Get the lowest possible address for which the space between it and zero is the given bit width.
 */
auto lowest_address_for_width(data::bits width) -> address;
} // namespace champsim

#endif
