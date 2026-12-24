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

#include "ptw.h"

#include <cmath>
#include <numeric>
#include <stdexcept>
#include <fmt/chrono.h>
#include <fmt/core.h>

#include "champsim.h"
#include "deadlock.h"
#include "instruction.h"
#include "ptw_builder.h" // for ptw_builder
#include "util/bits.h"   // for bitmask, lg2, splice_bits
#include "util/span.h"
#include "vmem.h"

PageTableWalker::PageTableWalker(champsim::ptw_builder b)
    : champsim::operable(b.m_clock_period), upper_levels(b.m_uls), lower_level(b.m_ll), fixed_latency(b.m_fixed_latency), NAME(b.m_name),
      MSHR_SIZE(b.m_mshr_size.value_or(std::lround(b.m_mshr_factor * std::floor(std::size(upper_levels))))),
      MAX_READ(b.m_max_tag_check.value_or(champsim::bandwidth::maximum_type{b.scaled_by_ul_size(b.m_bandwidth_factor)})),
      MAX_FILL(b.m_max_fill.value_or(champsim::bandwidth::maximum_type{b.scaled_by_ul_size(b.m_bandwidth_factor)})),
      HIT_LATENCY(b.m_clock_period * b.m_latency), vmem(b.m_vmem),
      CR3_addr(b.m_fixed_latency ? champsim::address{} : b.m_vmem->get_pte_pa(b.m_cpu, champsim::page_number{}, b.m_vmem->pt_levels).first)
{
  if (fixed_latency.has_value()) {
    if (fixed_latency->count() < 0 || clock_period.count() <= 0 || MSHR_SIZE == 0 || static_cast<long>(MAX_READ) <= 0 || static_cast<long>(MAX_FILL) <= 0) {
      throw std::runtime_error{NAME + ": fixed PTW requires nonnegative latency and positive clock period, mshr_size, max_read and max_write"};
    }
    return;
  }

  if (MSHR_SIZE == 0 && (!upper_levels.empty() || b.m_mshr_size.has_value())) {
    throw std::runtime_error{NAME + ": detailed PTW requires positive mshr_size"};
  }

  std::vector<decltype(b.m_pscl)::value_type> local_pscl_dims{};
  std::remove_copy_if(std::begin(b.m_pscl), std::end(b.m_pscl), std::back_inserter(local_pscl_dims), [](auto x) { return std::get<0>(x) == 0; });
  std::sort(std::begin(local_pscl_dims), std::end(local_pscl_dims), std::greater{});

  for (auto [level, sets, ways] : local_pscl_dims) {
    // The default builder supplies levels 5..2 even for shorter page tables.
    if (level > 1 && level <= vmem->pt_levels) {
      pscl_levels.push_back(level);
      pscl.emplace_back(sets, ways, pscl_indexer{vmem->shamt(level)}, pscl_tagger{vmem->shamt(level)});
    }
  }
}

PageTableWalker::mshr_type::mshr_type(const request_type& req, std::size_t level)
    : address(req.address), v_address(req.v_address), instr_depend_on_me(req.instr_depend_on_me), pf_metadata(req.pf_metadata), cpu(req.cpu),
      translation_level(level)
{
  asid[0] = req.asid[0];
  asid[1] = req.asid[1];
}

auto PageTableWalker::handle_read(const request_type& handle_pkt, channel_type* ul) -> std::optional<mshr_type>
{
  const auto asid = champsim::asid_value(handle_pkt.asid);
  const champsim::page_number page{handle_pkt.address};
  const bool shared = vmem->shares_page_table(handle_pkt.cpu, asid, page);
  const auto root = vmem->get_pte_pa(handle_pkt.cpu, vmem->shared_page_tables ? page : champsim::page_number{}, vmem->pt_levels, asid).first;
  // Both the root and a cached child identify the level we are about to read.
  pscl_entry walk_init{handle_pkt.address, root, vmem->pt_levels, handle_pkt.cpu, asid, shared};
  for (auto& cache : pscl) {
    if (auto hit = cache.check_hit(walk_init); hit.has_value()) {
      walk_init.ptw_addr = hit->ptw_addr;
      walk_init.level = hit->level;
    }
  }

  // A physical page may host several smaller page tables. Overwriting the
  // full page offset would lose the table's subpage index, including on a
  // PSCL hit in a different address space.
  const auto table_index_bits = static_cast<std::size_t>(champsim::lg2(vmem->pte_page_size.count()));
  champsim::address_slice walk_offset{
      champsim::dynamic_extent{champsim::data::bits{champsim::lg2(pte_entry::byte_multiple)}, table_index_bits},
      vmem->get_offset(handle_pkt.address, walk_init.level)};

  // translation_level counts the steps remaining *after* this read.
  mshr_type fwd_mshr{handle_pkt, walk_init.level - 1};
  fwd_mshr.address = champsim::address{champsim::splice(walk_init.ptw_addr, walk_offset)};
  fwd_mshr.v_address = handle_pkt.address;
  if (handle_pkt.response_requested) {
    fwd_mshr.to_return = {&ul->returned};
  }

  if constexpr (champsim::debug_print) {
    fmt::print("[{}] {} address: {} v_address: {} pt_page_offset: {} translation_level: {} cycle: {}\n", NAME, __func__, fwd_mshr.address, handle_pkt.v_address,
               walk_offset.to<int>(), walk_init.level, current_time.time_since_epoch() / clock_period);
  }

  return step_translation(fwd_mshr);
}

auto PageTableWalker::handle_fill(const mshr_type& fill_mshr) -> std::optional<mshr_type>
{
  if constexpr (champsim::debug_print) {
    champsim::dynamic_extent pte_offset_extent{champsim::data::bits{LOG2_PAGE_SIZE}, champsim::data::bits{champsim::lg2(pte_entry::byte_multiple)}};
    fmt::print("[{}] {} address: {} v_address: {} data: {} pt_page_offset: {} translation_level: {} cycle: {}\n", NAME, __func__, fill_mshr.address,
               fill_mshr.v_address, *fill_mshr.data, champsim::address_slice{pte_offset_extent, fill_mshr.data.value()}.to<int>(), fill_mshr.translation_level,
               current_time.time_since_epoch() / clock_period);
  }

  auto level = std::find(pscl_levels.begin(), pscl_levels.end(), fill_mshr.translation_level + 1);
  if (level != pscl_levels.end()) {
    const auto asid = champsim::asid_value(fill_mshr.asid);
    const bool shared = vmem->shares_page_table(fill_mshr.cpu, asid, champsim::page_number{fill_mshr.v_address});
    pscl.at(static_cast<std::size_t>(std::distance(pscl_levels.begin(), level)))
        .fill({fill_mshr.v_address, *fill_mshr.data, fill_mshr.translation_level, fill_mshr.cpu, asid, shared});
  }

  mshr_type fwd_mshr = fill_mshr;
  fwd_mshr.address = *fill_mshr.data;
  fwd_mshr.translation_level = fill_mshr.translation_level - 1;

  return step_translation(fwd_mshr);
}

auto PageTableWalker::step_translation(const mshr_type& source) -> std::optional<mshr_type>
{
  request_type packet;
  packet.address = source.address;
  packet.v_address = source.v_address;
  packet.pf_metadata = source.pf_metadata;
  packet.cpu = source.cpu;
  packet.asid[0] = source.asid[0];
  packet.asid[1] = source.asid[1];
  packet.is_translated = true;
  packet.type = access_type::TRANSLATION;

  bool success = lower_level->add_rq(packet);
  if (success) {
    return source;
  }

  return std::nullopt;
}

long PageTableWalker::operate()
{
  if (fixed_latency.has_value()) {
    return operate_fixed();
  }

  long progress{0};

  auto is_ready = [time = current_time](const auto& pkt) {
    return pkt.data.is_ready_at(time);
  };
  std::for_each(std::cbegin(lower_level->returned), std::cend(lower_level->returned), [this](const auto& pkt) { this->finish_packet(pkt); });
  progress += std::distance(std::cbegin(lower_level->returned), std::cend(lower_level->returned));
  lower_level->returned.clear();

  std::vector<mshr_type> next_steps{};

  champsim::bandwidth fill_bw{MAX_FILL};
  auto [complete_begin, complete_end] = champsim::get_span_p(std::cbegin(completed), std::cend(completed), fill_bw, is_ready);
  std::for_each(complete_begin, complete_end, [](auto& mshr_entry) {
    for (auto ret : mshr_entry.to_return) {
      ret->emplace_back(mshr_entry.v_address, mshr_entry.v_address, *mshr_entry.data, mshr_entry.pf_metadata, mshr_entry.instr_depend_on_me, mshr_entry.cpu,
                        mshr_entry.asid);
    }
  });
  fill_bw.consume(std::distance(complete_begin, complete_end));
  completed.erase(complete_begin, complete_end);

  auto [mshr_begin, mshr_end] = champsim::get_span_p(std::cbegin(finished), std::cend(finished), fill_bw, is_ready);
  std::tie(mshr_begin, mshr_end) = champsim::get_span_p(mshr_begin, mshr_end, [&next_steps, this](const auto& pkt) {
    auto result = this->handle_fill(pkt);
    if (result.has_value()) {
      next_steps.emplace_back(*result);
    }
    return result.has_value();
  });
  fill_bw.consume(std::distance(mshr_begin, mshr_end));
  finished.erase(mshr_begin, mshr_end);

  // A slot belongs to a walk until its final response is delivered. A
  // continuation keeps its existing slot, even while waiting on the cache.
  const auto pending = MSHR.size() + finished.size() + completed.size();
  champsim::bandwidth tag_bw{MAX_READ};
  for (auto* ul : upper_levels) {
    auto [rq_begin, rq_end] = champsim::get_span_p(std::cbegin(ul->RQ), std::cend(ul->RQ), tag_bw, [&next_steps, pending, ul, this](const auto& pkt) {
      if (pending + next_steps.size() >= MSHR_SIZE) {
        return false;
      }
      auto result = this->handle_read(pkt, ul);
      if (result.has_value()) {
        next_steps.emplace_back(*result);
      }
      return result.has_value();
    });
    tag_bw.consume(std::distance(rq_begin, rq_end));
    ul->RQ.erase(rq_begin, rq_end);
  }

  MSHR.insert(std::cend(MSHR), std::begin(next_steps), std::end(next_steps));
  progress += fill_bw.amount_consumed() + tag_bw.amount_consumed();

  if constexpr (champsim::debug_print) {
    if (progress > 0) {
      std::vector<champsim::address> mshr_addresses{};
      std::transform(std::begin(MSHR), std::end(MSHR), std::back_inserter(mshr_addresses), [](const auto& x) { return x.address; });
      fmt::print("[{}] {} MSHR contents: {} cycle: {}\n", NAME, __func__, mshr_addresses, current_time.time_since_epoch() / clock_period);
    }
  }

  return progress;
}

long PageTableWalker::operate_fixed()
{
  // This queue contains complete translations with known deadlines. No PSCL
  // lookup, PTE allocation, cache access or page-fault penalty is performed.
  champsim::bandwidth fill_bw{MAX_FILL};
  while (fill_bw.has_remaining() && !completed.empty() && completed.front().data.is_ready_at(current_time)) {
    const auto& entry = completed.front();
    for (auto* ret : entry.to_return) {
      ret->emplace_back(entry.v_address, entry.v_address, *entry.data, entry.pf_metadata, entry.instr_depend_on_me, entry.cpu, entry.asid);
    }
    completed.pop_front();
    fill_bw.consume();
  }

  champsim::bandwidth read_bw{MAX_READ};
  for (auto* ul : upper_levels) {
    while (read_bw.has_remaining() && completed.size() < MSHR_SIZE && !ul->RQ.empty()) {
      const auto delay = warmup ? champsim::chrono::picoseconds::zero() : *fixed_latency;
      if (delay > champsim::chrono::clock::time_point::max() - current_time) {
        throw std::runtime_error{NAME + ": fixed PTW completion time overflows the simulation clock"};
      }
      const auto& packet = ul->RQ.front();
      mshr_type entry{packet, 0};
      entry.v_address = packet.address;
      // The configured delay replaces the minor-fault penalty as well as the walk.
      const auto physical_page = vmem->va_to_pa(packet.cpu, champsim::page_number{packet.address}, champsim::asid_value(packet.asid)).first;
      entry.data = champsim::waitable{champsim::address{physical_page}, current_time + delay};
      if (packet.response_requested) {
        entry.to_return = {&ul->returned};
      }
      completed.push_back(std::move(entry));
      ul->RQ.pop_front();
      read_bw.consume();
    }
  }
  return fill_bw.amount_consumed() + read_bw.amount_consumed();
}

void PageTableWalker::finish_packet(const response_type& packet)
{
  auto finish_step = [this](auto mshr_entry) {
    auto [ppage, penalty] = this->vmem->get_pte_pa(mshr_entry.cpu, champsim::page_number{mshr_entry.v_address}, mshr_entry.translation_level,
                                                 champsim::asid_value(mshr_entry.asid));

    if constexpr (champsim::debug_print) {
      fmt::print("[{}] finish_packet address: {} v_address: {} data: {} translation_level: {} cycle: {} penalty: {}\n", NAME, mshr_entry.address,
                 mshr_entry.v_address, ppage, mshr_entry.translation_level, this->current_time.time_since_epoch() / this->clock_period,
                 penalty / this->clock_period);
    }

    return champsim::waitable{ppage, this->current_time + penalty + (this->warmup ? champsim::chrono::clock::duration{} : HIT_LATENCY)};
  };

  auto finish_last_step = [this](auto mshr_entry) {
    auto [ppage, penalty] = this->vmem->va_to_pa(mshr_entry.cpu, champsim::page_number{mshr_entry.v_address}, champsim::asid_value(mshr_entry.asid));

    if constexpr (champsim::debug_print) {
      fmt::print("[{}] complete_packet address: {} v_address: {} data: {} translation_level: {} clock: {} penalty: {}\n", NAME, mshr_entry.address,
                 mshr_entry.v_address, ppage, mshr_entry.translation_level, this->current_time.time_since_epoch() / this->clock_period,
                 penalty / this->clock_period);
    }

    return champsim::waitable{champsim::address{ppage}, this->current_time + penalty + (this->warmup ? champsim::chrono::clock::duration{} : HIT_LATENCY)};
  };

  auto matches_addr = [block = champsim::block_number{packet.address}](auto x) {
    return champsim::block_number{x.address} == block;
  };
  auto is_last_step = [](auto x) {
    return x.translation_level <= 0;
  };
  auto last_finished = std::partition(std::begin(MSHR), std::end(MSHR), matches_addr);

  std::for_each(std::begin(MSHR), last_finished, [is_last_step, finish_step, finish_last_step](auto& mshr_entry) {
    mshr_entry.data = is_last_step(mshr_entry) ? finish_last_step(mshr_entry) : finish_step(mshr_entry);
  });

  std::partition_copy(std::begin(MSHR), last_finished, std::back_inserter(completed), std::back_inserter(finished), is_last_step);
  MSHR.erase(std::begin(MSHR), last_finished);
}

void PageTableWalker::begin_phase()
{
  for (auto* ul : upper_levels) {
    channel_type::stats_type ul_new_roi_stats;
    channel_type::stats_type ul_new_sim_stats;
    ul->roi_stats = ul_new_roi_stats;
    ul->sim_stats = ul_new_sim_stats;
  }
}

// LCOV_EXCL_START Exclude the following function from LCOV
void PageTableWalker::print_deadlock()
{
  if (fixed_latency.has_value()) {
    champsim::range_print_deadlock(completed, NAME + "_FIXED", "v_address: {} physical_page: {}",
                                   [](const auto& entry) { return std::tuple{entry.v_address, *entry.data}; });
  }
  champsim::range_print_deadlock(MSHR, NAME + "_MSHR", "address: {} v_address: {} translation_level: {}",
                                 [](const auto& entry) { return std::tuple{entry.address, entry.v_address, entry.translation_level}; });
}
// LCOV_EXCL_STOP
