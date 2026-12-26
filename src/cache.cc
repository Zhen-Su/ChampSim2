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

#include "cache.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <fstream>
#include <iomanip>
#include <numeric>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <fmt/core.h>

#include "bandwidth.h"
#include "champsim.h"
#include "champsim_assert.h"
#include "chrono.h"
#include "deadlock.h"
#include "instruction.h"
#include "util/algorithm.h"
#include "util/bits.h"
#include "util/span.h"
#include "vmem.h"

CACHE::CACHE(CACHE&& other)
    : operable(other), hit_responses(std::move(other.hit_responses)), background_elapsed(other.background_elapsed), prefetch_asid(other.prefetch_asid),
      trace_peers(std::move(other.trace_peers)),
      directory(other.directory),
      directory_cpu(other.directory_cpu), initial_lines(std::move(other.initial_lines)), directory_level(other.directory_level),

      upper_levels(std::move(other.upper_levels)), lower_level(std::move(other.lower_level)), lower_translate(std::move(other.lower_translate)),

      cpu(other.cpu), NAME(std::move(other.NAME)), NUM_SET(other.NUM_SET), NUM_WAY(other.NUM_WAY), MSHR_SIZE(other.MSHR_SIZE), PQ_SIZE(other.PQ_SIZE),
      HIT_LATENCY(other.HIT_LATENCY), FILL_LATENCY(other.FILL_LATENCY), hit_return_latency(other.hit_return_latency),
      background_interval_cycles(other.background_interval_cycles), background_seed(other.background_seed), OFFSET_BITS(other.OFFSET_BITS),
      block(std::move(other.block)), MAX_TAG(other.MAX_TAG),
      MAX_FILL(other.MAX_FILL), prefetch_as_load(other.prefetch_as_load), match_offset_bits(other.match_offset_bits), virtual_prefetch(other.virtual_prefetch),
      track_writeback_cpu(other.track_writeback_cpu), perfect(other.perfect), vmem(other.vmem), pref_activate_mask(std::move(other.pref_activate_mask)),

      sim_stats(std::move(other.sim_stats)), roi_stats(std::move(other.roi_stats)),

      pref_module_pimpl(std::move(other.pref_module_pimpl)), repl_module_pimpl(std::move(other.repl_module_pimpl))
{
  pref_module_pimpl->bind(this);
  repl_module_pimpl->bind(this);
}

auto CACHE::operator=(CACHE&& other) -> CACHE&
{
  initial_lines = std::move(other.initial_lines);
  hit_return_latency = other.hit_return_latency;
  background_elapsed = other.background_elapsed;
  background_interval_cycles = other.background_interval_cycles;
  background_seed = other.background_seed;
  hit_responses = std::move(other.hit_responses);
  this->clock_period = other.clock_period;
  this->current_time = other.current_time;
  this->warmup = other.warmup;

  this->upper_levels = std::move(other.upper_levels);
  this->lower_level = std::move(other.lower_level);
  this->lower_translate = std::move(other.lower_translate);

  this->cpu = other.cpu;
  this->prefetch_asid = other.prefetch_asid;
  this->trace_peers = std::move(other.trace_peers);
  this->directory = other.directory;
  this->directory_cpu = other.directory_cpu;
  this->directory_level = other.directory_level;
  this->NAME = std::move(other.NAME);
  this->NUM_SET = other.NUM_SET;
  this->NUM_WAY = other.NUM_WAY;
  ;
  this->MSHR_SIZE = other.MSHR_SIZE;
  ;
  this->PQ_SIZE = other.PQ_SIZE;
  this->HIT_LATENCY = other.HIT_LATENCY;
  this->FILL_LATENCY = other.FILL_LATENCY;
  this->OFFSET_BITS = other.OFFSET_BITS;
  ;
  this->block = std::move(other.block);
  this->MAX_TAG = other.MAX_TAG;
  this->MAX_FILL = other.MAX_FILL;
  this->prefetch_as_load = other.prefetch_as_load;
  this->match_offset_bits = other.match_offset_bits;
  this->virtual_prefetch = other.virtual_prefetch;
  this->track_writeback_cpu = other.track_writeback_cpu;
  this->perfect = other.perfect;
  this->vmem = other.vmem;
  this->pref_activate_mask = std::move(other.pref_activate_mask);

  this->sim_stats = std::move(other.sim_stats);
  this->roi_stats = std::move(other.roi_stats);

  this->pref_module_pimpl = std::move(other.pref_module_pimpl);
  this->repl_module_pimpl = std::move(other.repl_module_pimpl);

  pref_module_pimpl->bind(this);
  repl_module_pimpl->bind(this);

  return *this;
}

CACHE::tag_lookup_type::tag_lookup_type(const request_type& req, bool local_pref, bool skip)
    : address(req.address), v_address(req.v_address), data(req.data), ip(req.ip), instr_id(req.instr_id), pf_metadata(req.pf_metadata), cpu(req.cpu),
      type(req.type), prefetch_from_this(local_pref), skip_fill(skip), is_translated(req.is_translated), trace_pa(req.trace_pa),
      trace_pa_valid(req.trace_pa_valid), trace_write_through(req.trace_write_through), trace_width(req.trace_width), store_group(req.store_group),
      asid{req.asid[0], req.asid[1]},
      instr_depend_on_me(req.instr_depend_on_me)
{
}

CACHE::fill_type::fill_type(const tag_lookup_type& req, champsim::chrono::clock::time_point _time_enqueued)
    : address(req.address), v_address(req.v_address), ip(req.ip), instr_id(req.instr_id), cpu(req.cpu), type(req.type),
      prefetch_from_this(req.prefetch_from_this), coherence_pending(req.coherence.granted), trace_pa_valid(req.trace_pa_valid),
      pending_write(req.type == access_type::WRITE), write_cpu(req.cpu), asid{req.asid[0], req.asid[1]}, time_enqueued(_time_enqueued),
      instr_depend_on_me(req.instr_depend_on_me), to_return(req.to_return)
{
}

CACHE::fill_type CACHE::fill_type::merge(fill_type predecessor, fill_type successor)
{
  std::vector<uint64_t> merged_instr{};
  std::vector<std::deque<response_type>*> merged_return{};

  std::set_union(std::begin(predecessor.instr_depend_on_me), std::end(predecessor.instr_depend_on_me), std::begin(successor.instr_depend_on_me),
                 std::end(successor.instr_depend_on_me), std::back_inserter(merged_instr));
  std::set_union(std::begin(predecessor.to_return), std::end(predecessor.to_return), std::begin(successor.to_return), std::end(successor.to_return),
                 std::back_inserter(merged_return));

  fill_type retval{(successor.type == access_type::PREFETCH) ? predecessor : successor};
  // A load merging after a store must not erase the pending write-through.
  retval.publish_store = predecessor.publish_store || successor.publish_store;
  retval.coherence_pending = predecessor.coherence_pending || successor.coherence_pending;
  retval.pending_write = predecessor.pending_write || successor.pending_write;
  retval.write_cpu = successor.pending_write ? successor.write_cpu : predecessor.write_cpu;

  // set the time enqueued to the predecessor unless its a demand into prefetch, in which case we use the successor
  retval.time_enqueued =
      ((successor.type != access_type::PREFETCH && predecessor.type == access_type::PREFETCH)) ? successor.time_enqueued : predecessor.time_enqueued;
  retval.instr_depend_on_me = merged_instr;
  retval.to_return = merged_return;
  retval.data_promise = predecessor.data_promise;

  if constexpr (champsim::debug_print) {
    if (successor.type == access_type::PREFETCH) {
      fmt::print("[MSHR] {} address {} type: {} into address {} type: {}\n", __func__, successor.address,
                 access_type_names.at(champsim::to_underlying(successor.type)), predecessor.address,
                 access_type_names.at(champsim::to_underlying(successor.type)));
    } else {
      fmt::print("[MSHR] {} address {} type: {} into address {} type: {}\n", __func__, predecessor.address,
                 access_type_names.at(champsim::to_underlying(predecessor.type)), successor.address,
                 access_type_names.at(champsim::to_underlying(successor.type)));
    }
  }

  return retval;
}

auto CACHE::fill_block(fill_type fill, uint32_t metadata) -> BLOCK
{
  CACHE::BLOCK to_fill;
  to_fill.valid = true;
  to_fill.prefetch = fill.prefetch_from_this;
  to_fill.page_table = fill.type == access_type::TRANSLATION;
  to_fill.dirty = fill.pending_write && !fill.publish_store;
  to_fill.address = fill.address;
  to_fill.v_address = fill.v_address;
  to_fill.data = fill.data_promise->data;
  to_fill.pf_metadata = metadata;
  to_fill.cpu = fill.cpu;
  to_fill.asid[0] = fill.asid[0];
  to_fill.asid[1] = fill.asid[1];

  return to_fill;
}

auto CACHE::matches_address(champsim::address addr) const
{
  return [match = addr.slice_upper(OFFSET_BITS), shamt = OFFSET_BITS](const auto& entry) {
    return entry.address.slice_upper(shamt) == match;
  };
}

// Only a translation cache has a virtual memory backend. An ordinary cache
// must still merge the same physical line across CPUs and address spaces.
template <typename T>
auto CACHE::matches_request(const T& req) const
{
  return [matches = matches_address(req.address), is_tlb = vmem != nullptr, &req](const auto& entry) {
    return matches(entry) && (!is_tlb || champsim::same_address_space(entry, req));
  };
}

template <typename T>
champsim::address CACHE::module_address(const T& element) const
{
  auto address = virtual_prefetch ? element.v_address : element.address;
  return champsim::address{address.slice_upper(match_offset_bits ? champsim::data::bits{} : OFFSET_BITS)};
}

namespace
{
auto trace_write_packet(champsim::address address, uint32_t cpu, bool through_l2)
{
  champsim::channel::request_type packet;
  packet.cpu = cpu;
  packet.address = packet.trace_pa = address;
  packet.trace_pa_valid = true;
  packet.trace_write_through = through_l2;
  packet.type = access_type::WRITE;
  packet.response_requested = false;
  return packet;
}
} // namespace

void CACHE::add_trace_peer(CACHE& l1d, CACHE& l2)
{
  trace_peers.push_back(&l1d);
  trace_peers.push_back(&l2);
}

void CACHE::connect_coherence(champsim::coherence_directory& shared, std::size_t core, champsim::coherence_level level)
{
  directory = &shared;
  directory_cpu = core;
  directory_level = level;
}

auto CACHE::resident_line(champsim::address address) -> BLOCK*
{
  auto [begin, end] = get_set_span(address);
  auto way = std::find_if(begin, end, [matches = matches_address(address)](const auto& line) { return line.valid && matches(line); });
  return way == end ? nullptr : &*way;
}

bool CACHE::is_shared_store(const tag_lookup_type& packet) const
{
  return !trace_peers.empty() && packet.trace_pa_valid && packet.type == access_type::WRITE;
}

bool CACHE::publish_trace_store(champsim::address address, uint32_t writer)
{
  // Traced shared writes keep private copies clean. A dirty line can still
  // predate a tagged access (e.g. an untagged write). Drain it first, and
  // remember a successful handoff if another write queue forces a retry.
  for (auto* peer : trace_peers) {
    if (auto* line = peer->resident_line(address); line != nullptr && line->dirty) {
      auto wb = trace_write_packet(line->address, line->cpu, !peer->trace_peers.empty());
      wb.data = line->data;
      wb.pf_metadata = line->pf_metadata;
      if (!peer->lower_level->add_wq(wb))
        return false;
      line->dirty = false;
    }
  }

  // Serialization point for the approximation: invalidate only after the
  // writer's L2 queue accepts the store. LLC traffic uses the normal channels.
  if (!lower_level->add_wq(trace_write_packet(address, writer, true)))
    return false;
  for (auto* peer : trace_peers)
    peer->invalidate_entry(address);
  return true;
}

bool CACHE::handle_fill(const fill_type& fill)
{
  cpu = fill.cpu;
  prefetch_asid = {fill.asid[0], fill.asid[1]};

  // A remote invalidation may race an older miss. Let the original waiters
  // finish, but never reinstall the invalidated line when its data arrives.
  if (fill.invalidated) {
    // A racing store still has to reach the LLC, even if its private line
    // was invalidated before the read-for-ownership response arrived.
    if (fill.publish_store && !publish_trace_store(fill.address, fill.cpu))
      return false;
    if (!fill.publish_store && fill.pending_write &&
        !lower_level->add_wq(trace_write_packet(fill.address, fill.cpu, !trace_peers.empty())))
      return false;
    for (auto* ret : fill.to_return)
      ret->emplace_back(fill.address, fill.v_address, fill.data_promise->data, fill.data_promise->pf_metadata, fill.instr_depend_on_me, fill.cpu, fill.asid);
    return true;
  }

  // find victim
  auto [set_begin, set_end] = get_set_span(fill.address);
  auto way = std::find_if_not(set_begin, set_end, [](auto x) { return x.valid; });
  if (way == set_end) {
    const auto victim_type = fill.pending_write ? access_type::WRITE : fill.type;
    way = std::next(set_begin, impl_find_victim(fill.cpu, fill.instr_id, get_set_index(fill.address), &*set_begin, fill.ip, fill.address, victim_type));
  }
  CHAMPSIM_ASSERT(set_begin <= way);
  CHAMPSIM_ASSERT(way <= set_end);
  CHAMPSIM_ASSERT(way != set_end || !fill.pending_write); // Writes may not bypass
  const auto way_idx = std::distance(set_begin, way);                 // cast protected by earlier assertion

  if constexpr (champsim::debug_print) {
    fmt::print("[{}] {} instr_id: {} address: {} v_address: {} set: {} way: {} type: {} prefetch_metadata: {} cycle_enqueued: {} cycle: {}\n", NAME, __func__,
               fill.instr_id, fill.address, fill.v_address, get_set_index(fill.address), way_idx, access_type_names.at(champsim::to_underlying(fill.type)),
               fill.data_promise->pf_metadata, (fill.time_enqueued.time_since_epoch()) / clock_period, (current_time.time_since_epoch()) / clock_period);
  }

  if (way != set_end && way->valid && way->dirty) {
    request_type writeback_packet;

    writeback_packet.cpu = track_writeback_cpu ? way->cpu : fill.cpu;
    writeback_packet.address = way->address;
    writeback_packet.data = way->data;
    writeback_packet.instr_id = fill.instr_id;
    writeback_packet.ip = champsim::address{};
    writeback_packet.type = access_type::WRITE;
    writeback_packet.pf_metadata = way->pf_metadata;
    writeback_packet.response_requested = false;

    if constexpr (champsim::debug_print) {
      fmt::print("[{}] {} evict address: {} v_address: {} prefetch_metadata: {}\n", NAME, __func__, writeback_packet.address, writeback_packet.v_address,
                 fill.data_promise->pf_metadata);
    }

    auto success = lower_level->add_wq(writeback_packet);
    if (!success) {
      return false;
    }
    way->dirty = false; // A pending write-through below can stall this fill.
  }

  if (fill.publish_store && !publish_trace_store(fill.address, fill.cpu))
    return false;

  champsim::address evicting_address{};
  if (way != set_end && way->valid) {
    evicting_address = module_address(*way);
  }

  auto metadata_thru = impl_prefetcher_cache_fill(module_address(fill), get_set_index(fill.address), way_idx, (fill.type == access_type::PREFETCH),
                                                  evicting_address, fill.data_promise->pf_metadata);
  impl_replacement_cache_fill(fill.cpu, get_set_index(fill.address), way_idx, module_address(fill), fill.ip, evicting_address, fill.type);

  if (way != set_end) {
    if (way->valid && way->prefetch) {
      ++sim_stats.pf_useless;
    }

    if (fill.type == access_type::PREFETCH) {
      ++sim_stats.pf_fill;
    }

    if (directory) {
      if (way->valid)
        directory->evict(way->address, directory_cpu, directory_level);
      directory->install(fill.address, directory_cpu, directory_level);
    }
    *way = fill_block(fill, metadata_thru);
    if (warmup)
      way->warmup_touch = static_cast<uint64_t>(current_time.time_since_epoch().count());
    if (track_writeback_cpu && way->dirty)
      way->cpu = fill.write_cpu;
  }

  // COLLECT STATS
  if (fill.type != access_type::PREFETCH)
    sim_stats.total_miss_latency_cycles += (current_time - (fill.time_enqueued + clock_period)) / clock_period;
  sim_stats.fill.increment(std::pair{fill.type, fill.cpu});

  response_type response{fill.address, fill.v_address, fill.data_promise->data, metadata_thru, fill.instr_depend_on_me, fill.cpu, fill.asid};
  for (auto* ret : fill.to_return) {
    ret->push_back(response);
  }

  return true;
}

bool CACHE::try_hit(const tag_lookup_type& handle_pkt)
{
  cpu = handle_pkt.cpu;
  prefetch_asid = {handle_pkt.asid[0], handle_pkt.asid[1]};

  if (handle_pkt.trace_write_through) {
    // Charge L2 tag bandwidth and latency but do not allocate on a miss.
    // In particular, an older queued write must not undo an invalidation.
    auto packet = trace_write_packet(handle_pkt.address, handle_pkt.cpu, false);
    packet.data = handle_pkt.data;
    packet.pf_metadata = handle_pkt.pf_metadata;
    if (!lower_level->add_wq(packet))
      return false;
    auto& counts = (perfect || resident_line(handle_pkt.address) != nullptr) ? sim_stats.hits : sim_stats.misses;
    counts.increment(std::pair{handle_pkt.type, handle_pkt.cpu});
    return true;
  }

  // A perfect cache hits on EVERY lookup, including the first access to a block
  // that was never filled -- the point is to measure headroom ("what if every
  // request hit here?"), so there is no such thing as a compulsory miss. The tag
  // array is therefore never consulted, never filled and never evicted, and the
  // level below this one sees no traffic at all.
  //
  // The prefetcher and the replacement policy are bypassed rather than called
  // with hit=true. Neither can affect a cache that cannot miss, and there is no
  // way index to hand the replacement policy: the block has no line, and the
  // RRIP policies index their state with .at(), so an out-of-range way would
  // throw rather than be ignored.
  //
  // A data cache has no line to answer from, so it echoes the request's data
  // field, which nothing above it reads. A TLB cannot do that: its response
  // data IS the translation, and the core never sets a request's data, so an
  // echoing TLB mapped every page to physical page 0. A perfect TLB therefore
  // answers with the real translation from the virtual memory it caches --
  // the same va_to_pa the page table walker's last step uses -- without the
  // walk and without the minor-fault penalty.
  //
  // Requests still arrive translated (the tag-check stage requires it), so a
  // perfect data cache still exercises the TLBs and the page table walker. To
  // model perfect translation as well, set perfect on the TLBs.
  if (perfect) {
    if (is_shared_store(handle_pkt) && !publish_trace_store(handle_pkt.address, handle_pkt.cpu))
      return false;
    sim_stats.hits.increment(std::pair{handle_pkt.type, handle_pkt.cpu});

    auto data = handle_pkt.data;
    if (vmem != nullptr) {
      // A TLB lookup's address is the virtual address. v_address is not: a
      // TLB's own prefetch leaves it empty, and the walker translates address
      // for the same reason.
      data = champsim::address{vmem->va_to_pa(handle_pkt.cpu, champsim::page_number{handle_pkt.address}, champsim::asid_value(handle_pkt.asid)).first};
    }
    response_type response{handle_pkt.address, handle_pkt.v_address, data, handle_pkt.pf_metadata, handle_pkt.instr_depend_on_me, handle_pkt.cpu, handle_pkt.asid};
    return_hit(handle_pkt, std::move(response));

    return true;
  }

  // access cache
  auto [set_begin, set_end] = get_set_span(handle_pkt.address);
  auto way = std::find_if(set_begin, set_end, [matcher = matches_request(handle_pkt)](const auto& x) { return x.valid && matcher(x); });
  const auto hit = (way != set_end);
  if (hit && is_shared_store(handle_pkt) && !publish_trace_store(handle_pkt.address, handle_pkt.cpu))
    return false;
  const auto useful_prefetch = (hit && way->prefetch && !handle_pkt.prefetch_from_this);

  if constexpr (champsim::debug_print) {
    fmt::print("[{}] {} instr_id: {} address: {} v_address: {} data: {} set: {} way: {} ({}) type: {} cycle: {}\n", NAME, __func__, handle_pkt.instr_id,
               handle_pkt.address, handle_pkt.v_address, handle_pkt.data, get_set_index(handle_pkt.address), std::distance(set_begin, way),
               hit ? "HIT" : "MISS", access_type_names.at(champsim::to_underlying(handle_pkt.type)), current_time.time_since_epoch() / clock_period);
  }

  auto metadata_thru = handle_pkt.pf_metadata;
  if (should_activate_prefetcher(handle_pkt)) {
    metadata_thru = impl_prefetcher_cache_operate(module_address(handle_pkt), handle_pkt.ip, hit, useful_prefetch, handle_pkt.type, metadata_thru);
  }

  // update replacement policy
  const auto way_idx = std::distance(set_begin, way);
  impl_update_replacement_state(handle_pkt.cpu, get_set_index(handle_pkt.address), way_idx, module_address(handle_pkt), handle_pkt.ip, {}, handle_pkt.type,
                                hit);

  if (hit) {
    if (warmup)
      way->warmup_touch = static_cast<uint64_t>(current_time.time_since_epoch().count());
    sim_stats.hits.increment(std::pair{handle_pkt.type, handle_pkt.cpu});

    response_type response{handle_pkt.address, handle_pkt.v_address, way->data, metadata_thru, handle_pkt.instr_depend_on_me, handle_pkt.cpu, handle_pkt.asid};
    return_hit(handle_pkt, std::move(response));

    if (handle_pkt.type == access_type::WRITE) {
      way->dirty = !is_shared_store(handle_pkt);
      if (track_writeback_cpu && way->dirty)
        way->cpu = handle_pkt.cpu;
    }

    // update prefetch stats and reset prefetch bit
    if (useful_prefetch) {
      ++sim_stats.pf_useful;
      way->prefetch = false;
    }
  }

  return hit;
}

auto CACHE::mshr_and_forward_packet(const tag_lookup_type& handle_pkt) -> std::pair<fill_type, request_type>
{
  fill_type to_allocate{handle_pkt, current_time};
  to_allocate.publish_store = is_shared_store(handle_pkt);

  request_type fwd_pkt;

  fwd_pkt.asid[0] = handle_pkt.asid[0];
  fwd_pkt.asid[1] = handle_pkt.asid[1];
  fwd_pkt.type = (handle_pkt.type == access_type::WRITE) ? access_type::RFO : handle_pkt.type;
  fwd_pkt.pf_metadata = handle_pkt.pf_metadata;
  fwd_pkt.cpu = handle_pkt.cpu;

  fwd_pkt.address = handle_pkt.address;
  fwd_pkt.v_address = handle_pkt.v_address;
  fwd_pkt.data = handle_pkt.data;
  fwd_pkt.instr_id = handle_pkt.instr_id;
  fwd_pkt.ip = handle_pkt.ip;

  fwd_pkt.instr_depend_on_me = handle_pkt.instr_depend_on_me;
  fwd_pkt.response_requested = (!handle_pkt.prefetch_from_this || !handle_pkt.skip_fill);

  return std::pair{std::move(to_allocate), std::move(fwd_pkt)};
}

bool CACHE::handle_miss(const tag_lookup_type& handle_pkt)
{
  if constexpr (champsim::debug_print) {
    fmt::print("[{}] {} instr_id: {} address: {} v_address: {} type: {} local_prefetch: {} cycle: {}\n", NAME, __func__, handle_pkt.instr_id,
               handle_pkt.address, handle_pkt.v_address, access_type_names.at(champsim::to_underlying(handle_pkt.type)), handle_pkt.prefetch_from_this,
               current_time.time_since_epoch() / clock_period);
  }

  cpu = handle_pkt.cpu;

  auto mshr_pkt = mshr_and_forward_packet(handle_pkt);
  const auto& to_allocate = mshr_pkt.first;

  auto find_fill = [matches = matches_request(handle_pkt)](auto& queue) -> fill_type* {
    auto it = std::find_if(queue.begin(), queue.end(), matches);
    return it == queue.end() ? nullptr : &*it;
  };
  auto* fill_entry = find_fill(MSHR);
  if (fill_entry == nullptr)
    fill_entry = find_fill(inflight_fills);

  if (fill_entry != nullptr) {
    // An older, invalidated miss must drain before a new miss to this line
    // can issue: the lower level may coalesce two outstanding requests.
    if (fill_entry->invalidated)
      return false;
    // A single merged response can name only one VA and ASID. A traced
    // load waits on the PA while a fallback load needs its original VA.
    // Drain the first miss and retry the other as a hit in that case.
    if (fill_entry->trace_pa_valid != handle_pkt.trace_pa_valid)
      return false;
    if (fill_entry->type == access_type::PREFETCH && handle_pkt.type != access_type::PREFETCH) {
      // Mark the prefetch as useful
      if (fill_entry->prefetch_from_this) {
        ++sim_stats.pf_useful;
      }
    }

    // COLLECT STATS
    sim_stats.miss_merge.increment(std::pair{to_allocate.type, to_allocate.cpu});

    *fill_entry = fill_type::merge(*fill_entry, to_allocate);
  } else if (handle_pkt.coherence.transfer) {
    // The remote cache has already supplied this line. Pay normal fill
    // bandwidth/latency without a second request to L2, LLC or memory.
    auto& fill = mshr_pkt.first;
    fill.data_promise = champsim::waitable{fill_type::returned_value{handle_pkt.data, handle_pkt.pf_metadata},
                                           current_time + (warmup ? champsim::chrono::clock::duration{} : FILL_LATENCY)};
    inflight_fills.push_back(std::move(fill));
  } else if (handle_pkt.type == access_type::WRITE && !match_offset_bits) {
    // A writeback allocates directly only if there is no pending access to
    // this line. Parallel read and write fills could install duplicate ways.
    return handle_write(handle_pkt);
  } else {
    if (MSHR.size() == MSHR_SIZE) { // not enough MSHR resource
      return false;  // TODO should we allow prefetches anyway if they will not be filled to this level?
    }

    const bool send_to_rq = (prefetch_as_load || handle_pkt.type != access_type::PREFETCH);
    bool success = send_to_rq ? lower_level->add_rq(mshr_pkt.second) : lower_level->add_pq(mshr_pkt.second);

    if (!success) {
      return false;
    }

    // Allocate an MSHR
    if (mshr_pkt.second.response_requested) {
      MSHR.emplace_back(std::move(mshr_pkt.first));
    }
  }

  sim_stats.misses.increment(std::pair{handle_pkt.type, handle_pkt.cpu});

  return true;
}

bool CACHE::handle_write(const tag_lookup_type& handle_pkt)
{
  if constexpr (champsim::debug_print) {
    fmt::print("[{}] {} instr_id: {} address: {} v_address: {} type: {} local_prefetch: {} cycle: {}\n", NAME, __func__, handle_pkt.instr_id,
               handle_pkt.address, handle_pkt.v_address, access_type_names.at(champsim::to_underlying(handle_pkt.type)), handle_pkt.prefetch_from_this,
               current_time.time_since_epoch() / clock_period);
  }

  fill_type to_allocate{handle_pkt, current_time};
  to_allocate.data_promise.ready_at(current_time + (warmup ? champsim::chrono::clock::duration{} : FILL_LATENCY));
  inflight_fills.push_back(to_allocate);

  sim_stats.misses.increment(std::pair{handle_pkt.type, handle_pkt.cpu});

  return true;
}

template <bool UpdateRequest>
auto CACHE::initiate_tag_check(champsim::channel* ul)
{
  return [time = current_time + (warmup ? champsim::chrono::clock::duration{} : HIT_LATENCY), ul](const auto& entry) {
    CACHE::tag_lookup_type retval{entry};
    retval.event_cycle = time;

    if constexpr (UpdateRequest) {
      if (entry.response_requested) {
        retval.to_return = {&ul->returned};
      }
    } else {
      (void)ul; // supress warning about ul being unused
    }

    if constexpr (champsim::debug_print) {
      fmt::print("[TAG] initiate_tag_check instr_id: {} address: {} v_address: {} type: {} response_requested: {}\n", retval.instr_id, retval.address,
                 retval.v_address, access_type_names.at(champsim::to_underlying(retval.type)), !std::empty(retval.to_return));
    }

    return retval;
  };
}

void CACHE::return_hit(const tag_lookup_type& packet, response_type response)
{
  // The line has already hit. Model only the data response flight, without
  // occupying a tag port, allocating an MSHR or delaying a downstream miss.
  if (!warmup && hit_return_latency.count() > 0 && !packet.to_return.empty()) {
    hit_responses.push_back({current_time + hit_return_latency, std::move(response), packet.to_return});
    return;
  }
  for (auto* ret : packet.to_return)
    ret->push_back(response);
}

namespace
{
// SplitMix64 indexed by event number. Results do not depend on the order
// in which other components run or on a library's random distribution.
uint64_t pressure_sample(uint64_t seed, uint64_t index)
{
  uint64_t x = seed + (index + 1) * 0x9e3779b97f4a7c15ULL;
  x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
  x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
  return x ^ (x >> 31);
}
} // namespace

void CACHE::sample_background_slot()
{
  // Sample one physical slot without retry. Empty ways absorb pressure and
  // dirty lines cannot be dropped without modeling their writeback. Removal
  // affects neither private copies nor outstanding transactions.
  const auto slot = pressure_sample(background_seed, sim_stats.background_attempts++) % block.size();
  auto& line = block[slot];
  if (!line.valid || line.dirty)
    return;
  if (line.prefetch)
    ++sim_stats.pf_useless;
  line.valid = false;
  ++sim_stats.background_evictions;
}

long CACHE::operate()
{
  long progress{0};
  // Charge pressure before this tick's lookups and fills. An external
  // eviction is not forward progress for the simulated workload.
  if (background_interval_cycles != 0 && !warmup && !perfect && ++background_elapsed == background_interval_cycles) {
    background_elapsed = 0;
    sample_background_slot();
  }
  while (!hit_responses.empty() && hit_responses.front().ready <= current_time) {
    const auto& hit = hit_responses.front();
    for (auto* ret : hit.destinations)
      ret->push_back(hit.response);
    hit_responses.pop_front();
    ++progress;
  }

  auto is_ready = [time = current_time](const auto& entry) {
    return entry.event_cycle <= time;
  };
  auto is_translated = [](const auto& entry) {
    return entry.is_translated;
  };

  // Finish returns
  std::for_each(std::cbegin(lower_level->returned), std::cend(lower_level->returned), [this](const auto& pkt) { this->finish_packet(pkt); });
  progress += std::distance(std::cbegin(lower_level->returned), std::cend(lower_level->returned));
  lower_level->returned.clear();

  // Finish translations
  if (lower_translate != nullptr) {
    std::for_each(std::cbegin(lower_translate->returned), std::cend(lower_translate->returned), [this](const auto& pkt) { this->finish_translation(pkt); });
    progress += std::distance(std::cbegin(lower_translate->returned), std::cend(lower_translate->returned));
    lower_translate->returned.clear();
  }

  // Perform fills
  champsim::bandwidth fill_bw{MAX_FILL};
  CHAMPSIM_ASSERT(fill_bw.amount_remaining() >= 0);
  if (!inflight_fills.empty() && fill_bw.amount_remaining() > 0) {
    auto [fill_begin, fill_end] = champsim::get_span_p(std::cbegin(inflight_fills), std::cend(inflight_fills), fill_bw,
                                                       [time = current_time](const auto& x) { return x.data_promise.is_ready_at(time); });
    auto complete_end = std::find_if_not(fill_begin, fill_end, [this](const auto& x) {
      if (!this->handle_fill(x))
        return false;
      if (x.coherence_pending)
        directory->complete(x.address);
      return true;
    });
    fill_bw.consume(std::distance(fill_begin, complete_end));
    inflight_fills.erase(fill_begin, complete_end);
  }

  // Initiate tag checks
  const champsim::bandwidth::maximum_type bandwidth_from_tag_checks{champsim::to_underlying(MAX_TAG) * (long)(HIT_LATENCY / clock_period)
                                                                    - (long)std::size(inflight_tag_check)};
  champsim::bandwidth initiate_tag_bw{std::clamp(bandwidth_from_tag_checks, champsim::bandwidth::maximum_type{0}, MAX_TAG)};
  CHAMPSIM_ASSERT(initiate_tag_bw.amount_remaining() >= 0);
  auto can_translate = [avail = (std::size(translation_stash) < static_cast<std::size_t>(MSHR_SIZE))](const auto& entry) {
    return avail || entry.is_translated;
  };
  long stash_bandwidth_consumed = 0;
  if (!translation_stash.empty() && initiate_tag_bw.amount_remaining() > 0) {
    stash_bandwidth_consumed =
        champsim::transform_while_n(translation_stash, std::back_inserter(inflight_tag_check), initiate_tag_bw, is_translated, initiate_tag_check<false>());
  }
  initiate_tag_bw.consume(stash_bandwidth_consumed);
  std::vector<long long> channels_bandwidth_consumed{};

  if (std::size(upper_levels) > 1) {
    std::rotate(upper_levels.begin(), upper_levels.begin() + 1, upper_levels.end());
  }

  // upper levels get an equal portion of the remaining bandwidth
  champsim::bandwidth::maximum_type per_upper_bandwidth =
      std::size(upper_levels) >= 1
          ? (champsim::bandwidth::maximum_type)std::max((size_t)initiate_tag_bw.amount_remaining() / std::size(upper_levels), size_t{1})
          : champsim::bandwidth::maximum_type{};

  for (auto* ul : upper_levels) {
    for (auto q : {std::ref(ul->WQ), std::ref(ul->RQ), std::ref(ul->PQ)}) {
      // this needs to be in this loop, we need to ensure that for cases where bandwidth doesn't divide nicely across upstreams,
      // we don't accidentally consume more bandwidth than expected
      champsim::bandwidth per_upper_tag_bw{std::min(per_upper_bandwidth, champsim::bandwidth::maximum_type{initiate_tag_bw.amount_remaining()})};
      CHAMPSIM_ASSERT(per_upper_tag_bw.amount_remaining() >= 0);
      long bandwidth_consumed = 0;
      if (!q.get().empty() && per_upper_tag_bw.amount_remaining() > 0) {
        bandwidth_consumed =
            champsim::transform_while_n(q.get(), std::back_inserter(inflight_tag_check), per_upper_tag_bw, can_translate, initiate_tag_check<true>(ul));
      }
      if constexpr (champsim::debug_print) {
        channels_bandwidth_consumed.push_back(bandwidth_consumed);
      }
      initiate_tag_bw.consume(bandwidth_consumed);
    }
  }

  long pq_bandwidth_consumed = 0;
  if (!internal_PQ.empty() && initiate_tag_bw.amount_remaining() > 0) {
    pq_bandwidth_consumed =
        champsim::transform_while_n(internal_PQ, std::back_inserter(inflight_tag_check), initiate_tag_bw, can_translate, initiate_tag_check<false>());
  }
  initiate_tag_bw.consume(pq_bandwidth_consumed);

  // Issue translations
  std::for_each(std::begin(inflight_tag_check), std::end(inflight_tag_check), [this](auto& x) { this->issue_translation(x); });
  std::for_each(std::begin(translation_stash), std::end(translation_stash), [this](auto& x) { this->issue_translation(x); });

  // Find entries that would be ready except that they have not finished translation, move them to the stash
  if (!inflight_tag_check.empty()) {
    auto [last_not_missed, stash_end] =
        champsim::extract_if(std::begin(inflight_tag_check), std::end(inflight_tag_check), std::back_inserter(translation_stash),
                             [is_ready, is_translated](const auto& x) { return is_ready(x) && !is_translated(x); });
    progress += std::distance(last_not_missed, std::end(inflight_tag_check));
    inflight_tag_check.erase(last_not_missed, std::end(inflight_tag_check));
  }

  // Perform tag checks
  auto do_handle_miss = [this](const auto& pkt) {
    // A blocked write-through is retried as a hit, never converted to a miss.
    if (pkt.trace_write_through || (is_shared_store(pkt) && (perfect || resident_line(pkt.address) != nullptr)))
      return false;
    return this->handle_miss(pkt);
  };
  champsim::bandwidth tag_check_bw{MAX_TAG};
  CHAMPSIM_ASSERT(tag_check_bw.amount_remaining() >= 0);
  if (!inflight_tag_check.empty() && tag_check_bw.amount_remaining() > 0) {
    auto tag_check_ready_begin = std::begin(inflight_tag_check);
    auto tag_check_ready_end = tag_check_ready_begin;
    auto slots = tag_check_bw.amount_remaining();
    const bool arbitrate = directory && directory_level == champsim::coherence_level::l1d;
    while (slots > 0 && tag_check_ready_end != std::end(inflight_tag_check) && is_ready(*tag_check_ready_end) && is_translated(*tag_check_ready_end)) {
      auto& pkt = *tag_check_ready_end++;
      if (arbitrate && pkt.trace_pa_valid && (pkt.type == access_type::LOAD || pkt.type == access_type::WRITE)) {
        if (pkt.store_group && !pkt.coherence.ticket && pkt.type == access_type::WRITE) {
          // A committed overwrite can join an older local write while it
          // waits for ownership. Never withdraw a FIFO ticket, and never
          // modify a request that already reached the tag or fill path.
          auto first = std::make_reverse_iterator(std::prev(tag_check_ready_end));
          auto last = std::make_reverse_iterator(tag_check_ready_begin);
          auto prev = std::find_if(first, last, [&pkt](const auto& older) {
            return older.store_group == pkt.store_group && older.coherence.ticket && older.instr_id < pkt.instr_id;
          });
          if (prev != last && (!prev->coherence.granted || prev->coherence.time > current_time) &&
              prev->store_count < directory->store_merge_limit() && prev->address == pkt.address &&
              prev->trace_width == pkt.trace_width && champsim::same_address_space(*prev, pkt)) {
            ++prev->store_count;
            directory->note_combined_store();
            pkt.combined = true;
            --slots;
            continue;
          }
        }
        const auto granted = pkt.coherence.granted;
        const auto ready = directory->ready(pkt.coherence, pkt.address, directory_cpu, pkt.type == access_type::WRITE, pkt.trace_width, current_time, warmup);
        // A new grant or a tag probe consumes a slot. Polling a pending
        // transfer must not block ready hits to unrelated lines.
        if (!ready && granted == pkt.coherence.granted)
          continue;
      }
      --slots;
    }
    if (arbitrate) {
      tag_check_ready_end = std::stable_partition(tag_check_ready_begin, tag_check_ready_end, [this](const auto& pkt) {
        return !pkt.coherence.ticket || (pkt.coherence.granted && pkt.coherence.time <= current_time);
      });
    }
    auto hits_end = std::stable_partition(tag_check_ready_begin, tag_check_ready_end, [this](const auto& pkt) {
      if (pkt.combined)
        return true;
      if (!this->try_hit(pkt))
        return false;
      if (pkt.coherence.granted)
        directory->complete(pkt.address);
      return true;
    });
    auto finish_tag_check_end = std::stable_partition(hits_end, tag_check_ready_end, do_handle_miss);
    tag_check_bw.consume(std::distance(tag_check_ready_begin, finish_tag_check_end));
    inflight_tag_check.erase(tag_check_ready_begin, finish_tag_check_end);
  }

  impl_prefetcher_cycle_operate();

  if constexpr (champsim::debug_print) {
    fmt::print("[{}] {} cycle completed: {} tags checked: {} remaining: {} stash consumed: {} remaining: {} channel consumed: {} pq consumed {} unused consume "
               "bw {}\n",
               NAME, __func__, current_time.time_since_epoch() / clock_period, tag_check_bw.amount_consumed(), std::size(inflight_tag_check),
               stash_bandwidth_consumed, std::size(translation_stash), channels_bandwidth_consumed, pq_bandwidth_consumed, initiate_tag_bw.amount_remaining());
  }

  return progress + fill_bw.amount_consumed() + initiate_tag_bw.amount_consumed() + tag_check_bw.amount_consumed();
}

// LCOV_EXCL_START exclude deprecated function
uint64_t CACHE::get_set(uint64_t address) const { return static_cast<uint64_t>(get_set_index(champsim::address{address})); }
// LCOV_EXCL_STOP

long CACHE::get_set_index(champsim::address address) const { return address.slice(champsim::dynamic_extent{OFFSET_BITS, champsim::lg2(NUM_SET)}).to<long>(); }

template <typename It>
std::pair<It, It> get_span(It anchor, typename std::iterator_traits<It>::difference_type set_idx, typename std::iterator_traits<It>::difference_type num_way)
{
  auto begin = std::next(anchor, set_idx * num_way);
  return {std::move(begin), std::next(begin, num_way)};
}

auto CACHE::get_set_span(champsim::address address) -> std::pair<set_type::iterator, set_type::iterator>
{
  const auto set_idx = get_set_index(address);
  CHAMPSIM_ASSERT(set_idx < NUM_SET);
  return get_span(std::begin(block), static_cast<set_type::difference_type>(set_idx), NUM_WAY); // safe cast because of prior assert
}

auto CACHE::get_set_span(champsim::address address) const -> std::pair<set_type::const_iterator, set_type::const_iterator>
{
  const auto set_idx = get_set_index(address);
  CHAMPSIM_ASSERT(set_idx < NUM_SET);
  return get_span(std::cbegin(block), static_cast<set_type::difference_type>(set_idx), NUM_WAY); // safe cast because of prior assert
}

// LCOV_EXCL_START exclude deprecated function
uint64_t CACHE::get_way(uint64_t address, uint64_t /*unused set index*/) const
{
  champsim::address intern_addr{address};
  auto [begin, end] = get_set_span(intern_addr);
  return static_cast<uint64_t>(std::distance(begin, std::find_if(begin, end, matches_address(champsim::address{address}))));
}
// LCOV_EXCL_STOP

void CACHE::retain_warmup_lines(unsigned percent, unsigned pte_percent, const std::vector<unsigned>& by_cpu, bool keep_recent)
{
  if (percent > 100 || pte_percent > 100 || std::any_of(by_cpu.begin(), by_cpu.end(), [](auto pct) { return pct > 100; }))
    throw std::invalid_argument{"warmup retention must be in [0,100]"};
  if (vmem != nullptr || perfect)
    return;

  // The default hash gives all copies with the same quota the same choice.
  // When profiling disjoint streams, attribute each line to its filling
  // requester. A shared LLC line occupies just one slot, even on aliases.
  auto evict = [this](auto& line) {
    if (directory)
      directory->evict(line.address, directory_cpu, directory_level);
    line.valid = false;
  };
  std::vector<std::vector<BLOCK*>> streams(by_cpu.size() + 1);
  for (auto& line : block) {
    if (!line.valid || line.dirty)
      continue;
    const auto stream = std::min<std::size_t>(line.cpu, by_cpu.size());
    const auto quota = stream < by_cpu.size() ? by_cpu[stream] : percent;
    if (keep_recent && !line.page_table && quota != 0 && quota != 100) {
      streams[stream].push_back(&line);
      continue;
    }
    const auto id = champsim::block_number{line.address}.to<uint64_t>();
    const auto bucket = ((id * 0x9e3779b97f4a7c15ULL) >> 32) * 100 >> 32;
    if (bucket >= (line.page_table ? pte_percent : quota))
      evict(line);
  }
  for (std::size_t i = 0; i < streams.size(); ++i) {
    auto& lines = streams[i];
    if (lines.empty())
      continue;
    const auto quota = i < by_cpu.size() ? by_cpu[i] : percent;
    const auto cut = lines.begin() + static_cast<std::ptrdiff_t>((lines.size() * quota + 50) / 100);
    std::nth_element(lines.begin(), cut, lines.end(), [](const auto* a, const auto* b) {
      return std::tie(a->warmup_touch, a->address) > std::tie(b->warmup_touch, b->address);
    });
    std::for_each(cut, lines.end(), [&](auto* line) { evict(*line); });
  }
}

void CACHE::retain_warmup_by_set(std::vector<std::reference_wrapper<CACHE>> caches, const champsim::simulation_knobs& knobs)
{
  const auto& quotas = knobs.warmup_data_by_cpu;
  if (knobs.warmup_retention_pct > 100 || knobs.warmup_pte_retention_pct > 100 ||
      std::any_of(quotas.begin(), quotas.end(), [](auto pct) { return pct > 100; }))
    throw std::invalid_argument{"warmup retention must be in [0,100]"};

  // One decision per physical block. Prefer its LLC set, then the largest
  // remaining cache for lines that survive only in non-inclusive private caches.
  caches.erase(std::remove_if(caches.begin(), caches.end(), [](const CACHE& c) { return c.vmem != nullptr || c.perfect; }), caches.end());
  std::stable_sort(caches.begin(), caches.end(), [](const CACHE& a, const CACHE& b) {
    if ((a.NAME == "LLC") != (b.NAME == "LLC"))
      return a.NAME == "LLC";
    if (a.block.size() != b.block.size())
      return a.block.size() > b.block.size();
    return a.NAME < b.NAME;
  });
  struct resident {
    uint64_t touch = 0;
    bool dirty = false, pte = false, assigned = false, discard = false;
  };
  const auto id = [](const BLOCK& line) { return champsim::block_number{line.address}.to<uint64_t>(); };
  std::unordered_map<uint64_t, resident> state;
  for (const CACHE& cache : caches) {
    for (const auto& line : cache.block) {
      if (!line.valid)
        continue;
      auto& entry = state[id(line)];
      entry.dirty |= line.dirty;
      entry.pte |= line.page_table;
      entry.touch = std::max(entry.touch, line.warmup_touch);
    }
  }

  // Round fractional ways stochastically using a repeatable, traversal-
  // independent sample. Sparse one-line sets must still obey the quota in
  // expectation. Use the same set pressure for all requesters in that set.
  const auto sample = [seed = knobs.warmup_seed](uint64_t set) { return pressure_sample(seed, set) % 100; };
  struct candidate {
    std::size_t stream;
    uint64_t physical;
    resident* entry;
  };
  std::vector<candidate> lines;
  for (const CACHE& cache : caches) {
    for (std::size_t set = 0; set < cache.NUM_SET; ++set) {
      lines.clear();
      for (std::size_t way = 0; way < cache.NUM_WAY; ++way) {
        const auto& line = cache.block[set * cache.NUM_WAY + way];
        if (!line.valid)
          continue;
        const auto key = id(line);
        auto& entry = state.at(key);
        if (entry.assigned || entry.dirty)
          continue;
        entry.assigned = true;
        if (entry.pte) {
          // Same independent selection as the existing PTE policy.
          entry.discard = (((key * 0x9e3779b97f4a7c15ULL) >> 32) * 100 >> 32) >= knobs.warmup_pte_retention_pct;
        } else {
          lines.push_back({std::min<std::size_t>(line.cpu, quotas.size()), key, &entry});
        }
      }
      std::sort(lines.begin(), lines.end(), [](const candidate& a, const candidate& b) {
        return std::tie(a.stream, a.entry->touch, a.physical) > std::tie(b.stream, b.entry->touch, b.physical);
      });
      for (auto first = lines.begin(); first != lines.end();) {
        const auto stream = first->stream;
        const auto end = std::find_if(first, lines.end(), [stream](const auto& x) { return x.stream != stream; });
        const auto quota = stream < quotas.size() ? quotas[stream] : knobs.warmup_retention_pct;
        const auto scaled = static_cast<uint64_t>(std::distance(first, end)) * quota;
        const auto keep = scaled / 100 + (sample(set) < scaled % 100);
        std::for_each(first + static_cast<std::ptrdiff_t>(keep), end, [](const auto& x) { x.entry->discard = true; });
        first = end;
      }
    }
  }
  for (CACHE& cache : caches) {
    for (auto& line : cache.block) {
      if (line.valid && state.at(id(line)).discard) {
        if (cache.directory)
          cache.directory->evict(line.address, cache.directory_cpu, cache.directory_level);
        line.valid = false;
      }
    }
  }
}

long CACHE::invalidate_entry(champsim::address inval_addr)
{
  auto matches = matches_address(inval_addr);
  for (auto* queue : {&MSHR, &inflight_fills}) {
    for (auto& pending : *queue)
      if (matches(pending))
        pending.invalidated = true;
  }
  auto [begin, end] = get_set_span(inval_addr);
  auto inv_way = std::find_if(begin, end, [matches](const auto& way) { return way.valid && matches(way); });

  if (inv_way != end) {
    if (directory)
      directory->evict(inv_way->address, directory_cpu, directory_level);
    inv_way->valid = false;
  }

  return std::distance(begin, inv_way);
}

bool CACHE::prefetch_line(champsim::address pf_addr, bool fill_this_level, uint32_t prefetch_metadata)
{
  ++sim_stats.pf_requested;

  if (std::size(internal_PQ) >= PQ_SIZE) {
    return false;
  }

  request_type pf_packet;
  pf_packet.type = access_type::PREFETCH;
  pf_packet.pf_metadata = prefetch_metadata;
  pf_packet.cpu = cpu;
  pf_packet.asid[0] = prefetch_asid[0];
  pf_packet.asid[1] = prefetch_asid[1];
  pf_packet.address = pf_addr;
  pf_packet.v_address = virtual_prefetch ? pf_addr : champsim::address{};
  pf_packet.is_translated = !virtual_prefetch;

  internal_PQ.emplace_back(pf_packet, true, !fill_this_level);
  ++sim_stats.pf_issued;

  return true;
}

// LCOV_EXCL_START exclude deprecated function
bool CACHE::prefetch_line(uint64_t pf_addr, bool fill_this_level, uint32_t prefetch_metadata)
{
  return prefetch_line(champsim::address{pf_addr}, fill_this_level, prefetch_metadata);
}

bool CACHE::prefetch_line(uint64_t /*deprecated*/, uint64_t /*deprecated*/, uint64_t pf_addr, bool fill_this_level, uint32_t prefetch_metadata)
{
  return prefetch_line(champsim::address{pf_addr}, fill_this_level, prefetch_metadata);
}
// LCOV_EXCL_STOP

void CACHE::finish_packet(const response_type& packet)
{
  // check MSHR information
  auto mshr_entry = std::find_if(std::begin(MSHR), std::end(MSHR), matches_request(packet));

  // sanity check
  if (mshr_entry == MSHR.end()) {
    fmt::print(stderr, "[{}_MSHR] {} cannot find a matching entry! address: {} v_address: {}\n", NAME, __func__, packet.address, packet.v_address);
    CHAMPSIM_ASSERT(0);
  }

  // MSHR holds the most updated information about this request
  fill_type::returned_value finished_value{packet.data, packet.pf_metadata};
  mshr_entry->data_promise = champsim::waitable{finished_value, current_time + (warmup ? champsim::chrono::clock::duration{} : FILL_LATENCY)};
  if constexpr (champsim::debug_print) {
    fmt::print("[{}_MSHR] finish_packet instr_id: {} address: {} data: {} type: {} current: {}\n", this->NAME, mshr_entry->instr_id, mshr_entry->address,
               mshr_entry->data_promise->data, access_type_names.at(champsim::to_underlying(mshr_entry->type)), current_time.time_since_epoch() / clock_period);
  }

  std::iter_swap(mshr_entry, std::begin(MSHR));
  inflight_fills.push_back(MSHR.front());
  MSHR.pop_front();
}

void CACHE::finish_translation(const response_type& packet)
{
  auto matches_vpage = [page_num = champsim::page_number{packet.v_address}, &packet](const auto& entry) {
    return !entry.is_translated && champsim::page_number{entry.v_address} == page_num && champsim::same_address_space(entry, packet);
  };
  auto mark_translated = [p_page = champsim::page_number{packet.data}, this](auto& entry) {
    [[maybe_unused]] auto old_address = entry.address;
    // The translator supplies timing and the fallback PPN. The *request*
    // owns the precise guest PA, even when multiple lookups share a TLB miss.
    entry.address = entry.trace_pa_valid ? entry.trace_pa : champsim::address{champsim::splice(p_page, champsim::page_offset{entry.v_address})};
    entry.is_translated = true;

    if constexpr (champsim::debug_print) {
      fmt::print("[{}_TRANSLATE] finish_translation old: {} paddr: {} vaddr: {} type: {} cycle: {}\n", this->NAME, old_address, entry.address, entry.v_address,
                 access_type_names.at(champsim::to_underlying(entry.type)), this->current_time.time_since_epoch() / this->clock_period);
    }
  };

  // Restart stashed translations
  auto finish_begin = std::find_if_not(std::begin(translation_stash), std::end(translation_stash), [](const auto& x) { return x.is_translated; });
  auto finish_end = std::stable_partition(finish_begin, std::end(translation_stash), matches_vpage);
  std::for_each(finish_begin, finish_end, mark_translated);

  // Find all packets that match the page of the returned packet
  for (auto& entry : inflight_tag_check) {
    if (matches_vpage(entry)) {
      mark_translated(entry);
    }
  }
}

void CACHE::issue_translation(tag_lookup_type& q_entry) const
{
  if (!q_entry.translate_issued && !q_entry.is_translated) {
    request_type fwd_pkt;
    fwd_pkt.asid[0] = q_entry.asid[0];
    fwd_pkt.asid[1] = q_entry.asid[1];
    fwd_pkt.type = access_type::LOAD;
    fwd_pkt.cpu = q_entry.cpu;

    fwd_pkt.address = q_entry.address;
    fwd_pkt.v_address = q_entry.v_address;
    fwd_pkt.data = q_entry.data;
    fwd_pkt.instr_id = q_entry.instr_id;
    fwd_pkt.ip = q_entry.ip;

    fwd_pkt.instr_depend_on_me = q_entry.instr_depend_on_me;
    fwd_pkt.is_translated = true;

    q_entry.translate_issued = lower_translate->add_rq(fwd_pkt);
    if constexpr (champsim::debug_print) {
      if (q_entry.translate_issued) {
        fmt::print("[TRANSLATE] do_issue_translation instr_id: {} paddr: {} vaddr: {} type: {}\n", q_entry.instr_id, q_entry.address, q_entry.v_address,
                   access_type_names.at(champsim::to_underlying(q_entry.type)));
      }
    }
  }
}

std::size_t CACHE::get_mshr_occupancy() const { return std::size(MSHR); }

std::vector<std::size_t> CACHE::get_rq_occupancy() const
{
  std::vector<std::size_t> retval;
  std::transform(std::begin(upper_levels), std::end(upper_levels), std::back_inserter(retval), [](auto ulptr) { return ulptr->rq_occupancy(); });
  return retval;
}

std::vector<std::size_t> CACHE::get_wq_occupancy() const
{
  std::vector<std::size_t> retval;
  std::transform(std::begin(upper_levels), std::end(upper_levels), std::back_inserter(retval), [](auto ulptr) { return ulptr->wq_occupancy(); });
  return retval;
}

std::vector<std::size_t> CACHE::get_pq_occupancy() const
{
  std::vector<std::size_t> retval;
  std::transform(std::begin(upper_levels), std::end(upper_levels), std::back_inserter(retval), [](auto ulptr) { return ulptr->pq_occupancy(); });
  retval.push_back(std::size(internal_PQ));
  return retval;
}

// LCOV_EXCL_START exclude deprecated function
std::size_t CACHE::get_occupancy(uint8_t queue_type, uint64_t /*deprecated*/) const
{
  if (queue_type == 0) {
    return get_mshr_occupancy();
  }
  return 0;
}

std::size_t CACHE::get_occupancy(uint8_t queue_type, champsim::address /*deprecated*/) const
{
  if (queue_type == 0) {
    return get_mshr_occupancy();
  }
  return 0;
}
// LCOV_EXCL_STOP

std::size_t CACHE::get_mshr_size() const { return MSHR_SIZE; }
std::vector<std::size_t> CACHE::get_rq_size() const
{
  std::vector<std::size_t> retval;
  std::transform(std::begin(upper_levels), std::end(upper_levels), std::back_inserter(retval), [](auto ulptr) { return ulptr->rq_size(); });
  return retval;
}

std::vector<std::size_t> CACHE::get_wq_size() const
{
  std::vector<std::size_t> retval;
  std::transform(std::begin(upper_levels), std::end(upper_levels), std::back_inserter(retval), [](auto ulptr) { return ulptr->wq_size(); });
  return retval;
}

std::vector<std::size_t> CACHE::get_pq_size() const
{
  std::vector<std::size_t> retval;
  std::transform(std::begin(upper_levels), std::end(upper_levels), std::back_inserter(retval), [](auto ulptr) { return ulptr->pq_size(); });
  retval.push_back(PQ_SIZE);
  return retval;
}

// LCOV_EXCL_START exclude deprecated function
std::size_t CACHE::get_size(uint8_t queue_type, champsim::address /*deprecated*/) const
{
  if (queue_type == 0) {
    return get_mshr_size();
  }
  return 0;
}

std::size_t CACHE::get_size(uint8_t queue_type, uint64_t /*deprecated*/) const
{
  if (queue_type == 0) {
    return get_mshr_size();
  }
  return 0;
}
// LCOV_EXCL_STOP

namespace
{
double occupancy_ratio(std::size_t occ, std::size_t sz) { return std::ceil(occ) / std::ceil(sz); }

std::vector<double> occupancy_ratio_vec(std::vector<std::size_t> occ, std::vector<std::size_t> sz)
{
  std::vector<double> retval;
  std::transform(std::begin(occ), std::end(occ), std::begin(sz), std::back_inserter(retval), occupancy_ratio);
  return retval;
}
} // namespace

double CACHE::get_mshr_occupancy_ratio() const { return ::occupancy_ratio(get_mshr_occupancy(), get_mshr_size()); }

std::vector<double> CACHE::get_rq_occupancy_ratio() const { return ::occupancy_ratio_vec(get_rq_occupancy(), get_rq_size()); }

std::vector<double> CACHE::get_wq_occupancy_ratio() const { return ::occupancy_ratio_vec(get_wq_occupancy(), get_wq_size()); }

std::vector<double> CACHE::get_pq_occupancy_ratio() const { return ::occupancy_ratio_vec(get_pq_occupancy(), get_pq_size()); }

void CACHE::impl_prefetcher_initialize() const { pref_module_pimpl->impl_prefetcher_initialize(); }

uint32_t CACHE::impl_prefetcher_cache_operate(champsim::address addr, champsim::address ip, bool cache_hit, bool useful_prefetch, access_type type,
                                              uint32_t metadata_in) const
{
  return pref_module_pimpl->impl_prefetcher_cache_operate(addr, ip, cache_hit, useful_prefetch, type, metadata_in);
}

uint32_t CACHE::impl_prefetcher_cache_fill(champsim::address addr, long set, long way, bool prefetch, champsim::address evicted_addr,
                                           uint32_t metadata_in) const
{
  return pref_module_pimpl->impl_prefetcher_cache_fill(addr, set, way, prefetch, evicted_addr, metadata_in);
}

void CACHE::impl_prefetcher_cycle_operate() const { pref_module_pimpl->impl_prefetcher_cycle_operate(); }

void CACHE::impl_prefetcher_final_stats() const { pref_module_pimpl->impl_prefetcher_final_stats(); }

void CACHE::impl_prefetcher_branch_operate(champsim::address ip, uint8_t branch_type, champsim::address branch_target) const
{
  pref_module_pimpl->impl_prefetcher_branch_operate(ip, branch_type, branch_target);
}

void CACHE::impl_initialize_replacement() const { repl_module_pimpl->impl_initialize_replacement(); }

long CACHE::impl_find_victim(uint32_t triggering_cpu, uint64_t instr_id, long set, const BLOCK* current_set, champsim::address ip, champsim::address full_addr,
                             access_type type) const
{
  return repl_module_pimpl->impl_find_victim(triggering_cpu, instr_id, set, current_set, ip, full_addr, type);
}

void CACHE::impl_update_replacement_state(uint32_t triggering_cpu, long set, long way, champsim::address full_addr, champsim::address ip,
                                          champsim::address victim_addr, access_type type, bool hit) const
{
  repl_module_pimpl->impl_update_replacement_state(triggering_cpu, set, way, full_addr, ip, victim_addr, type, hit);
}

void CACHE::impl_replacement_cache_fill(uint32_t triggering_cpu, long set, long way, champsim::address full_addr, champsim::address ip,
                                        champsim::address victim_addr, access_type type) const
{
  repl_module_pimpl->impl_replacement_cache_fill(triggering_cpu, set, way, full_addr, ip, victim_addr, type);
}

void CACHE::impl_replacement_final_stats() const { repl_module_pimpl->impl_replacement_final_stats(); }

void CACHE::load_initial_lines(const std::string& path, const VirtualMemory& memory)
{
  std::ifstream input{path};
  if (!input || memory.synthetic_base == 0 || perfect || virtual_prefetch)
    throw std::runtime_error{"prime_lines requires a readable list, a guest PA partition and a non-perfect, physically addressed cache"};

  std::unordered_set<uint64_t> seen;
  std::vector<std::size_t> occupancy(NUM_SET);
  std::vector<champsim::address> lines;
  for (std::string row; std::getline(input, row);) {
    if (!row.empty() && row.back() == '\r')
      row.pop_back();
    uint64_t pa = 0;
    const auto end = row.data() + row.size();
    if (row.size() < 3 || row.substr(0, 2) != "0x")
      throw std::runtime_error{"prime_lines expects one 0x-prefixed physical address per line"};
    const auto parsed = std::from_chars(row.data() + 2, end, pa, 16);
    if (parsed.ec != std::errc{} || parsed.ptr != end || pa % BLOCK_SIZE || !seen.insert(pa).second)
      throw std::runtime_error{"prime_lines requires unique, aligned physical cache line addresses"};
    const champsim::address addr{pa};
    memory.validate_trace_pa(addr, BLOCK_SIZE);
    if (++occupancy.at(get_set_index(addr)) > NUM_WAY)
      throw std::runtime_error{"prime_lines working set exceeds the cache associativity"};
    lines.push_back(addr);
  }
  if (!input.eof() || lines.empty())
    throw std::runtime_error{"prime_lines could not read a nonempty initial working set"};
  initial_lines = std::move(lines);
}

void CACHE::initialize()
{
  impl_prefetcher_initialize();
  impl_initialize_replacement();
  // The initializer wrote each of these lines before measurement. Restore
  // replacement order without fabricating requests, prefetches or TLB hits.
  for (const auto addr : initial_lines) {
    auto [first, last] = get_set_span(addr);
    auto way = std::find_if(first, last, [](const auto& line) { return !line.valid; });
    CHAMPSIM_ASSERT(way != last);
    way->address = addr;
    way->valid = way->dirty = true;
    impl_replacement_cache_fill(0, get_set_index(addr), std::distance(first, way), addr, {}, {}, access_type::WRITE);
  }
  initial_lines.clear();
}

namespace
{
cache_stats::occupancy_sample sample_occupancy(const CACHE& cache)
{
  cache_stats::occupancy_sample sample;
  for (const auto& line : cache.block) {
    if (line.valid) {
      ++sample.valid_lines;
      sample.dirty_lines += line.dirty;
      sample.pte_lines += line.page_table;
    }
  }
  return sample;
}
} // namespace

void CACHE::begin_phase()
{
  background_elapsed = 0;
  // The warmup filter has already run. Scan once at the phase boundary,
  // including primed lines and excluding invalid slots with stale flags.
  sim_stats = stats_type{};
  sim_stats.name = NAME;
  sim_stats.capacity_lines = block.size();
  sim_stats.start_occupancy = sim_stats.end_occupancy = sample_occupancy(*this);
  roi_stats = sim_stats;

  for (auto* ul : upper_levels) {
    channel_type::stats_type ul_new_roi_stats;
    channel_type::stats_type ul_new_sim_stats;
    ul->roi_stats = ul_new_roi_stats;
    ul->sim_stats = ul_new_sim_stats;
  }
}

void CACHE::end_phase(unsigned finished_cpu)
{
  finished_cpu = finished_cpu;
  // Each core completion refreshes the endpoint. The last one determines
  // the reported contents of the shared LLC.
  sim_stats.end_occupancy = sample_occupancy(*this);
  roi_stats.end_occupancy = sim_stats.end_occupancy;
  roi_stats.total_miss_latency_cycles = sim_stats.total_miss_latency_cycles;
  roi_stats.background_attempts = sim_stats.background_attempts;
  roi_stats.background_evictions = sim_stats.background_evictions;

  roi_stats.hits = sim_stats.hits;
  roi_stats.misses = sim_stats.misses;
  roi_stats.miss_merge = sim_stats.miss_merge;
  roi_stats.fill = sim_stats.fill;

  roi_stats.pf_requested = sim_stats.pf_requested;
  roi_stats.pf_issued = sim_stats.pf_issued;
  roi_stats.pf_useful = sim_stats.pf_useful;
  roi_stats.pf_useless = sim_stats.pf_useless;
  roi_stats.pf_fill = sim_stats.pf_fill;

  for (auto* ul : upper_levels) {
    ul->roi_stats.RQ_ACCESS = ul->sim_stats.RQ_ACCESS;
    ul->roi_stats.RQ_FULL = ul->sim_stats.RQ_FULL;
    ul->roi_stats.RQ_TO_CACHE = ul->sim_stats.RQ_TO_CACHE;

    ul->roi_stats.PQ_ACCESS = ul->sim_stats.PQ_ACCESS;
    ul->roi_stats.PQ_FULL = ul->sim_stats.PQ_FULL;
    ul->roi_stats.PQ_TO_CACHE = ul->sim_stats.PQ_TO_CACHE;

    ul->roi_stats.WQ_ACCESS = ul->sim_stats.WQ_ACCESS;
    ul->roi_stats.WQ_FULL = ul->sim_stats.WQ_FULL;
    ul->roi_stats.WQ_TO_CACHE = ul->sim_stats.WQ_TO_CACHE;
  }
}

template <typename T>
bool CACHE::should_activate_prefetcher(const T& pkt) const
{
  return !pkt.prefetch_from_this && std::count(std::begin(pref_activate_mask), std::end(pref_activate_mask), pkt.type) > 0;
}

// LCOV_EXCL_START Exclude the following function from LCOV
void CACHE::print_deadlock()
{
  std::string_view mshr_write{"instr_id: {} address: {} v_addr: {} type: {} ready: {}"};
  auto mshr_pack = [time = current_time](const auto& entry) {
    return std::tuple{entry.instr_id, entry.address, entry.v_address, access_type_names.at(champsim::to_underlying(entry.type)),
                      entry.data_promise.is_ready_at(time)};
  };

  std::string_view tag_check_write{"instr_id: {} address: {} v_addr: {} is_translated: {} translate_issued: {} event_cycle: {}"};
  auto tag_check_pack = [period = clock_period](const auto& entry) {
    return std::tuple{entry.instr_id,      entry.address,          entry.v_address,
                      entry.is_translated, entry.translate_issued, entry.event_cycle.time_since_epoch() / period};
  };

  champsim::range_print_deadlock(MSHR, NAME + "_MSHR", mshr_write, mshr_pack);
  champsim::range_print_deadlock(inflight_tag_check, NAME + "_tags", tag_check_write, tag_check_pack);
  champsim::range_print_deadlock(translation_stash, NAME + "_translation", tag_check_write, tag_check_pack);

  std::string_view q_writer{"instr_id: {} address: {} v_addr: {} type: {} translated: {}"};
  auto q_entry_pack = [](const auto& entry) {
    return std::tuple{entry.instr_id, entry.address, entry.v_address, access_type_names.at(champsim::to_underlying(entry.type)), entry.is_translated};
  };

  for (auto* ul : upper_levels) {
    champsim::range_print_deadlock(ul->RQ, NAME + "_RQ", q_writer, q_entry_pack);
    champsim::range_print_deadlock(ul->WQ, NAME + "_WQ", q_writer, q_entry_pack);
    champsim::range_print_deadlock(ul->PQ, NAME + "_PQ", q_writer, q_entry_pack);
  }
}
// LCOV_EXCL_STOP
