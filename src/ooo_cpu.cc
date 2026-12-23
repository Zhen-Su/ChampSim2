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

#include "ooo_cpu.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <numeric>
#include <stdexcept>
#include <fmt/chrono.h>
#include <fmt/core.h>
#include <fmt/ranges.h>

#include "cache.h"
#include "champsim.h"
#include "champsim_assert.h"
#include "deadlock.h"
#include "event_listeners.h"
#include "instruction.h"
#include "util/span.h"
#include "vmem.h"

long O3_CPU::operate()
{
  long progress{0};
  progress += retire_rob();                    // retire
  progress += complete_inflight_instruction(); // finalize execution
  progress += execute_instruction();           // execute instructions
  progress += schedule_instruction();          // schedule instructions
  progress += handle_memory_return();          // finalize memory transactions
  progress += operate_lsq();                   // execute memory transactions

  progress += dispatch_instruction(); // dispatch
  progress += decode_instruction();   // decode
  progress += promote_to_decode();

  progress += fetch_instruction(); // fetch
  progress += check_dib();
  initialize_instruction();

  return progress;
}

void O3_CPU::initialize()
{
  // BRANCH PREDICTOR & BTB
  impl_initialize_branch_predictor();
  impl_initialize_btb();
}

void O3_CPU::begin_phase()
{
  begin_phase_instr = num_retired;
  begin_phase_time = current_time;

  // Record where the next phase begins
  stats_type stats;
  stats.name = "CPU " + std::to_string(cpu);
  stats.begin_instrs = num_retired;
  stats.begin_cycles = begin_phase_time.time_since_epoch() / clock_period;
  sim_stats = stats;
}

void O3_CPU::end_phase(unsigned finished_cpu)
{
  // Record where the phase ended (overwrite if this is later)
  sim_stats.end_instrs = num_retired;
  sim_stats.end_cycles = current_time.time_since_epoch() / clock_period;

  if (finished_cpu == this->cpu) {
    finish_phase_instr = num_retired;
    finish_phase_time = current_time;

    roi_stats = sim_stats;
  }
}

void O3_CPU::initialize_instruction()
{
  champsim::bandwidth instrs_to_read_this_cycle{
      std::min(FETCH_WIDTH, champsim::bandwidth::maximum_type{static_cast<long>(IFETCH_BUFFER_SIZE - std::size(IFETCH_BUFFER))})};

  bool stop_fetch = false;
  while (!waiting_for_isb && current_time >= fetch_resume_time && instrs_to_read_this_cycle.has_remaining() && !stop_fetch && !std::empty(input_queue)) {
    instrs_to_read_this_cycle.consume();

    stop_fetch = do_init_instruction(input_queue.front());

    // Add to IFETCH_BUFFER
    IFETCH_BUFFER.push_back(std::move(input_queue.front()));
    input_queue.pop_front();

    IFETCH_BUFFER.back().ready_time = current_time;
  }
}

namespace
{
void do_stack_pointer_folding(ooo_model_instr& arch_instr)
{
  // The exact, true value of the stack pointer for any given instruction can usually be determined immediately after the instruction is decoded without
  // waiting for the stack pointer's dependency chain to be resolved.
  bool writes_sp = (std::count(std::begin(arch_instr.destination_registers), std::end(arch_instr.destination_registers), champsim::REG_STACK_POINTER) > 0);
  if (writes_sp) {
    // Avoid creating register dependencies on the stack pointer for calls, returns, pushes, and pops, but not for variable-sized changes in the
    // stack pointer position. reads_other indicates that the stack pointer is being changed by a variable amount, which can't be determined before
    // execution.
    bool reads_other =
        (std::count_if(std::begin(arch_instr.source_registers), std::end(arch_instr.source_registers),
                       [](auto r) { return r != champsim::REG_STACK_POINTER && r != champsim::REG_FLAGS && r != champsim::REG_INSTRUCTION_POINTER; })
         > 0);
    if ((arch_instr.is_branch) || !(std::empty(arch_instr.destination_memory) && std::empty(arch_instr.source_memory)) || (!reads_other)) {
      auto nonsp_end = std::remove(std::begin(arch_instr.destination_registers), std::end(arch_instr.destination_registers), champsim::REG_STACK_POINTER);
      arch_instr.destination_registers.erase(nonsp_end, std::end(arch_instr.destination_registers));
    }
  }
}
} // namespace

bool O3_CPU::do_predict_branch(ooo_model_instr& arch_instr)
{
  bool stop_fetch = false;

  // handle branch prediction for all instructions as at this point we do not know if the instruction is a branch
  sim_stats.total_branch_types.increment(arch_instr.branch);
  auto [predicted_branch_target, always_taken] = impl_btb_prediction(arch_instr.ip, arch_instr.branch);
  arch_instr.branch_prediction = impl_predict_branch(arch_instr.ip, predicted_branch_target, always_taken, arch_instr.branch) || always_taken;
  if (!arch_instr.branch_prediction) {
    predicted_branch_target = champsim::address{};
  }

  if (arch_instr.is_branch) {
    if constexpr (champsim::debug_print) {
      fmt::print("[BRANCH] instr_id: {} ip: {} taken: {}\n", arch_instr.instr_id, arch_instr.ip, arch_instr.branch_taken);
    }

    // call code prefetcher every time the branch predictor is used
    l1i->impl_prefetcher_branch_operate(arch_instr.ip, arch_instr.branch, predicted_branch_target);

    if (predicted_branch_target != arch_instr.branch_target
        || (((arch_instr.branch == BRANCH_CONDITIONAL) || (arch_instr.branch == BRANCH_OTHER))
            && arch_instr.branch_taken != arch_instr.branch_prediction)) { // conditional branches are re-evaluated at decode when the target is computed
      sim_stats.total_rob_occupancy_at_branch_mispredict += std::size(ROB);
      sim_stats.branch_type_misses.increment(arch_instr.branch);
      if (!warmup) {
        fetch_resume_time = champsim::chrono::clock::time_point::max();
        stop_fetch = true;
        arch_instr.branch_mispredicted = true;

        // Only the first freeze starts the clock: a second misprediction can be
        // detected while fetch is already frozen, and the lost cycles overlap.
        if (!fetch_stalled_on_mispredict) {
          fetch_stalled_on_mispredict = true;
          fetch_stall_begin = current_time;
        }
      }
    } else {
      stop_fetch = arch_instr.branch_taken; // if correctly predicted taken, then we can't fetch anymore instructions this cycle
    }

    impl_update_btb(arch_instr.ip, arch_instr.branch_target, arch_instr.branch_taken, arch_instr.branch);
    impl_last_branch_result(arch_instr.ip, arch_instr.branch_target, arch_instr.branch_taken, arch_instr.branch);
  }

  return stop_fetch;
}

bool O3_CPU::do_init_instruction(ooo_model_instr& arch_instr)
{
  // Validate before DIB hits or store forwarding can bypass the cache path.
  if (trace_vmem != nullptr && use_trace_pa) {
    auto validate = [&](champsim::address va, champsim::address pa, unsigned width) {
      trace_vmem->validate_trace_pa(pa, width);
      if (trace_vmem->shared_page_tables && arch_instr.explicit_asid) {
        const auto asid = static_cast<uint16_t>((arch_instr.asid[0] << 8) | arch_instr.asid[1]);
        trace_vmem->observe_trace_mapping(cpu, asid, va, pa);
      }
    };
    if (arch_instr.arm_fetch_physical)
      validate(arch_instr.ip, arch_instr.arm_fetch_pa, 4);
    for (const auto& fragment : arch_instr.arm_memory.fragments) {
      if (fragment.physical && !fragment.io)
        validate(fragment.va, fragment.pa, fragment.width);
    }
  }

  // fast warmup eliminates register dependencies between instructions branch predictor, cache contents, and prefetchers are still warmed up
  if (warmup) {
    arch_instr.source_registers.clear();
    arch_instr.destination_registers.clear();
  }

  // A64 calls use LR. A traced SP destination is an explicit architectural
  // write (including pre/post-index writeback) and participates in renaming.
  if (!arch_instr.is_aarch64)
    ::do_stack_pointer_folding(arch_instr);
  if (arch_instr.arm_metadata && arm_execution.enabled()) {
    arch_instr.arm_memory.split_pair(arch_instr.arm_opcode);
    if (champsim::aarch64::writes_base(arch_instr.arm_opcode)) {
      const auto rn = (arch_instr.arm_opcode >> 5) & 31;
      const auto base = rn == 31 ? champsim::REG_STACK_POINTER : static_cast<int>(64 + rn);
      const auto& dest = arch_instr.destination_registers;
      const auto it = std::find(dest.begin(), dest.end(), base);
      if (it != dest.end())
        arch_instr.arm_base_destination = static_cast<int8_t>(it - dest.begin());
    }
  }
  if (!warmup && arm_ordering && arch_instr.arm_metadata && champsim::aarch64::decode_order(arch_instr.arm_opcode) == champsim::aarch64::ordering::instruction)
    waiting_for_isb = true;
  return do_predict_branch(arch_instr);
}

long O3_CPU::check_dib()
{
  // scan through IFETCH_BUFFER to find instructions that hit in the decoded instruction buffer
  auto begin = std::find_if(std::begin(IFETCH_BUFFER), std::end(IFETCH_BUFFER), [](const ooo_model_instr& x) { return !x.dib_checked; });
  auto [window_begin, window_end] = champsim::get_span(begin, std::end(IFETCH_BUFFER), champsim::bandwidth{FETCH_WIDTH});
  std::for_each(window_begin, window_end, [this](auto& ifetch_entry) { this->do_check_dib(ifetch_entry); });
  return std::distance(window_begin, window_end);
}

void O3_CPU::do_check_dib(ooo_model_instr& instr)
{
  // Check DIB to see if we recently fetched this line
  auto dib_result = DIB.check_hit({instr.ip, instr.memory_asid()});

  // Every instruction is checked exactly once -- `dib_checked` below gates
  // re-entry -- so this is the only site that charges a DIB lookup, and the
  // hit/miss counts sum to one lookup per fetched instruction. The fill is at
  // decode (`do_dib_update`), not here, so a whole cold fetch group misses.
  if (dib_result) {
    sim_stats.dib_hits++;

    // The cache line is in the L0, so we can mark this as complete
    instr.fetch_completed = true;

    // Also mark it as decoded
    instr.decoded = true;

    // It can be acted on immediately
    instr.ready_time = current_time;
  } else {
    sim_stats.dib_misses++;
  }

  instr.dib_checked = true;

  if constexpr (champsim::debug_print) {
    fmt::print("[DIB] {} instr_id: {} ip: {} hit: {} cycle: {}\n", __func__, instr.instr_id, instr.ip, dib_result.has_value(),
               current_time.time_since_epoch() / clock_period);
  }
}

long O3_CPU::fetch_instruction()
{
  long progress{0};

  // Fetch a single cache line
  auto fetch_ready = [](const ooo_model_instr& x) {
    return x.dib_checked && !x.fetch_issued;
  };

  // Find the chunk of instructions in the block
  auto no_match_ip = [](const auto& lhs, const auto& rhs) {
    return lhs.memory_asid() != rhs.memory_asid() || champsim::block_number{lhs.ip} != champsim::block_number{rhs.ip} ||
           lhs.arm_fetch_physical != rhs.arm_fetch_physical ||
           (lhs.arm_fetch_physical && champsim::block_number{lhs.arm_fetch_pa} != champsim::block_number{rhs.arm_fetch_pa});
  };

  auto l1i_req_begin = std::find_if(std::begin(IFETCH_BUFFER), std::end(IFETCH_BUFFER), fetch_ready);
  for (champsim::bandwidth l1i_bw{L1I_BANDWIDTH}; l1i_bw.has_remaining() && l1i_req_begin != std::end(IFETCH_BUFFER); l1i_bw.consume()) {
    auto l1i_req_end = std::adjacent_find(l1i_req_begin, std::end(IFETCH_BUFFER), no_match_ip);
    if (l1i_req_end != std::end(IFETCH_BUFFER)) {
      l1i_req_end = std::next(l1i_req_end); // adjacent_find returns the first of the non-equal elements
    }

    // Issue to L1I
    auto success = do_fetch_instruction(l1i_req_begin, l1i_req_end);
    if (success) {
      std::for_each(l1i_req_begin, l1i_req_end, [](auto& x) { x.fetch_issued = true; });
      ++progress;
    }

    l1i_req_begin = std::find_if(l1i_req_end, std::end(IFETCH_BUFFER), fetch_ready);
  }

  return progress;
}

bool O3_CPU::do_fetch_instruction(std::deque<ooo_model_instr>::iterator begin, std::deque<ooo_model_instr>::iterator end)
{
  CacheBus::request_type fetch_packet;
  fetch_packet.v_address = begin->ip;
  fetch_packet.trace_pa_valid = use_trace_pa && begin->arm_fetch_physical;
  fetch_packet.trace_pa = begin->arm_fetch_pa;
  const auto asid = begin->memory_asid();
  std::copy(asid.begin(), asid.end(), fetch_packet.asid);
  fetch_packet.instr_id = begin->instr_id;
  fetch_packet.ip = begin->ip;

  std::transform(begin, end, std::back_inserter(fetch_packet.instr_depend_on_me), [](const auto& instr) { return instr.instr_id; });

  if constexpr (champsim::debug_print) {
    fmt::print("[IFETCH] {} instr_id: {} ip: {} dependents: {} event_cycle: {}\n", __func__, begin->instr_id, begin->ip,
               std::size(fetch_packet.instr_depend_on_me), begin->ready_time.time_since_epoch() / clock_period);
  }

  return L1I_bus.issue_read(fetch_packet);
}

long O3_CPU::promote_to_decode()
{
  auto is_decoded = [](const ooo_model_instr& x) {
    return x.decoded;
  };

  auto fetch_complete_and_ready = [time = current_time](const auto& x) {
    return x.fetch_completed && x.ready_time <= time;
  };

  champsim::bandwidth available_fetch_bandwidth{
      std::min(FETCH_WIDTH, std::min(champsim::bandwidth::maximum_type{static_cast<long>(DIB_HIT_BUFFER_SIZE - std::size(DIB_HIT_BUFFER))},
                                     champsim::bandwidth::maximum_type{static_cast<long>(DECODE_BUFFER_SIZE - std::size(DECODE_BUFFER))}))};

  auto fetched_check_end = std::find_if(std::begin(IFETCH_BUFFER), std::end(IFETCH_BUFFER), [](const ooo_model_instr& x) { return !x.fetch_completed; });
  // find the first not fetch completed
  auto [window_begin, window_end] = champsim::get_span_p(std::begin(IFETCH_BUFFER), fetched_check_end, available_fetch_bandwidth, fetch_complete_and_ready);
  auto decoded_window_end = std::stable_partition(window_begin, window_end, is_decoded); // reorder instructions
  auto mark_for_decode = [time = current_time, lat = DECODE_LATENCY, warmup = warmup](auto& x) {
    return x.ready_time = time + (warmup ? champsim::chrono::clock::duration{} : lat);
  };
  // to DIB_HIT_BUFFER. Warmup is free here for the same reason it is free in
  // mark_for_decode: warmup exists to populate structures, not to be timed, and
  // charging one path but not the other made the two front-end routes
  // asymmetric during warmup in a way nothing intended.
  auto mark_for_dib = [time = current_time, lat = DIB_HIT_LATENCY, warmup = warmup](auto& x) {
    return x.ready_time = time + (warmup ? champsim::chrono::clock::duration{} : lat);
  };

  std::for_each(window_begin, decoded_window_end, mark_for_dib); // assume DECODE_LATENCY = DIB_HIT_LATENCY
  std::move(window_begin, decoded_window_end, std::back_inserter(DIB_HIT_BUFFER));
  // to DECODE_BUFFER

  std::for_each(decoded_window_end, window_end, mark_for_decode);
  std::move(decoded_window_end, window_end, std::back_inserter(DECODE_BUFFER));

  long progress{std::distance(window_begin, window_end)};
  IFETCH_BUFFER.erase(window_begin, window_end);
  return progress;
}
long O3_CPU::decode_instruction()
{
  auto is_ready = [time = current_time](const auto& x) {
    return x.ready_time <= time;
  };

  auto dib_hit_buffer_begin = std::begin(DIB_HIT_BUFFER);
  auto dib_hit_buffer_end = dib_hit_buffer_begin;
  auto decode_buffer_begin = std::begin(DECODE_BUFFER);
  auto decode_buffer_end = decode_buffer_begin;

  champsim::bandwidth available_decode_bandwidth{DECODE_WIDTH};

  // bw move instructions to dispatch_buffer
  champsim::bandwidth available_dib_inorder_bandwidth{
      std::min(DIB_INORDER_WIDTH, champsim::bandwidth::maximum_type{static_cast<long>(DISPATCH_BUFFER_SIZE - std::size(DISPATCH_BUFFER))})};

  // conditions choose how many instructions sent to dispatch_buffer
  while (dib_hit_buffer_end != std::end(DIB_HIT_BUFFER) && decode_buffer_end != std::end(DECODE_BUFFER) && available_dib_inorder_bandwidth.has_remaining()
         && available_decode_bandwidth.has_remaining() && is_ready(std::min(*dib_hit_buffer_end, *decode_buffer_end, ooo_model_instr::program_order))) {
    if (ooo_model_instr::program_order(*dib_hit_buffer_end, *decode_buffer_end)) {
      dib_hit_buffer_end++;
      available_dib_inorder_bandwidth.consume();
    } else {
      decode_buffer_end++;
      available_dib_inorder_bandwidth.consume();
      available_decode_bandwidth.consume();
    }
  }
  while (dib_hit_buffer_end != std::end(DIB_HIT_BUFFER) && available_dib_inorder_bandwidth.has_remaining() && is_ready(*dib_hit_buffer_end)
         && (decode_buffer_end == std::end(DECODE_BUFFER) || ooo_model_instr::program_order(*dib_hit_buffer_end, *decode_buffer_end))) {
    dib_hit_buffer_end++;
    available_dib_inorder_bandwidth.consume();
  }
  while (decode_buffer_end != std::end(DECODE_BUFFER) && available_dib_inorder_bandwidth.has_remaining() && available_decode_bandwidth.has_remaining()
         && is_ready(*decode_buffer_end)
         && (dib_hit_buffer_end == std::end(DIB_HIT_BUFFER) || ooo_model_instr::program_order(*decode_buffer_end, *dib_hit_buffer_end))) {
    decode_buffer_end++;
    available_dib_inorder_bandwidth.consume();
    available_decode_bandwidth.consume();
  }

  // decode instructions have not decoded, merge instructions with dib_hit_buffer then send to dispatch_buffer
  auto do_decode = [&, this](auto& db_entry) {
    this->do_dib_update(db_entry);

    // Resume fetch
    if (db_entry.branch_mispredicted) {
      // These branches detect the misprediction at decode
      if ((db_entry.branch == BRANCH_DIRECT_JUMP) || (db_entry.branch == BRANCH_DIRECT_CALL)
          || (((db_entry.branch == BRANCH_CONDITIONAL) || (db_entry.branch == BRANCH_OTHER)) && db_entry.branch_taken == db_entry.branch_prediction)) {
        // clear the branch_mispredicted bit so we don't attempt to resume fetch again at execute
        db_entry.branch_mispredicted = 0;
        // pay misprediction penalty
        this->resume_fetch_after_mispredict();
      }
    }
    // Add to dispatch
    db_entry.ready_time = this->current_time + (this->warmup ? champsim::chrono::clock::duration{} : this->DISPATCH_LATENCY);

    if constexpr (champsim::debug_print) {
      fmt::print("[DECODE] do_decode instr_id: {} time: {}\n", db_entry.instr_id, this->current_time.time_since_epoch() / this->clock_period);
    }
  };

  auto do_dib_hit = [&, this](auto& hit) {
    hit.ready_time = this->current_time + (this->warmup ? champsim::chrono::clock::duration{} : this->DISPATCH_LATENCY);
  };

  std::for_each(decode_buffer_begin, decode_buffer_end, do_decode);
  std::for_each(dib_hit_buffer_begin, dib_hit_buffer_end, do_dib_hit);

  long progress{std::distance(dib_hit_buffer_begin, dib_hit_buffer_end) + std::distance(decode_buffer_begin, decode_buffer_end)};

  std::merge(dib_hit_buffer_begin, dib_hit_buffer_end, decode_buffer_begin, decode_buffer_end, std::back_inserter(DISPATCH_BUFFER),
             ooo_model_instr::program_order);
  // Report architectural destinations from both paths in program order,
  // before renaming replaces them with physical register numbers.
  for (auto it = std::prev(DISPATCH_BUFFER.end(), progress); it != DISPATCH_BUFFER.end(); ++it) {
    for (auto reg : it->destination_registers)
      impl_branch_decode_notify(it->instr_id, static_cast<uint8_t>(reg), it->is_aarch64);
  }
  DECODE_BUFFER.erase(decode_buffer_begin, decode_buffer_end);
  DIB_HIT_BUFFER.erase(dib_hit_buffer_begin, dib_hit_buffer_end);

  return progress;
}

void O3_CPU::do_dib_update(const ooo_model_instr& instr) { DIB.fill({instr.ip, instr.memory_asid()}); }

long O3_CPU::dispatch_instruction()
{
  champsim::bandwidth available_dispatch_bandwidth{DISPATCH_WIDTH};

  // dispatch DISPATCH_WIDTH instructions into the ROB
  while (available_dispatch_bandwidth.has_remaining() && !std::empty(DISPATCH_BUFFER) && DISPATCH_BUFFER.front().ready_time <= current_time
         && std::size(ROB) != ROB_SIZE
         && ((std::size_t)std::count_if(std::begin(LQ), std::end(LQ), [](const auto& lq_entry) { return !lq_entry.has_value(); })
             >= DISPATCH_BUFFER.front().num_loads())
         && ((DISPATCH_BUFFER.front().num_stores() + std::size(SQ)) <= SQ_SIZE)) {
    ROB.push_back(std::move(DISPATCH_BUFFER.front()));
    DISPATCH_BUFFER.pop_front();
    do_memory_scheduling(ROB.back());

    available_dispatch_bandwidth.consume();
    ROB.back().ready_time = current_time + (warmup ? champsim::chrono::clock::duration{} : SCHEDULING_LATENCY);
  }

  if (!DISPATCH_BUFFER.empty() && (DISPATCH_BUFFER.front().num_loads() > LQ.size() || DISPATCH_BUFFER.front().num_stores() > SQ_SIZE))
    throw std::runtime_error{"a single instruction exceeds the load/store queue capacity after splitting accesses"};
  return available_dispatch_bandwidth.amount_consumed();
}

void O3_CPU::throw_register_file_too_small(const ooo_model_instr& instr, unsigned long needed) const
{
  const auto free = reg_allocator.count_free_registers();
  throw std::runtime_error{fmt::format(
      "runtime config: ooo_cpu.cpu{}.register_file_size = {} is too small for this trace: the oldest instruction (instr_id {}) needs {} register{} to "
      "rename, with {} free; the other {} hold architectural registers the trace has already used. A physical register is freed only when a newer "
      "write of the same architectural register retires, and no older instruction is in flight, so the core cannot proceed. The register file must "
      "hold every architectural register the trace uses, plus the registers one instruction renames.",
      cpu, REGISTER_FILE_SIZE, instr.instr_id, needed, needed == 1 ? "" : "s", free, REGISTER_FILE_SIZE - free)};
}

long O3_CPU::schedule_instruction()
{
  // Renaming is in program order: the walk stops at the first instruction the
  // free registers cannot cover. Skipping an unscheduled instruction that is not
  // ready yet keeps that order only because dispatch sets ready_time in program
  // order, so no younger unscheduled instruction is ready before it.
  champsim::bandwidth search_bw{SCHEDULER_SIZE};
  int progress{0};
  for (auto rob_it = std::begin(ROB); rob_it != std::end(ROB) && search_bw.has_remaining(); ++rob_it) {
    if (!rob_it->scheduled && rob_it->ready_time <= current_time) {
      // The free-register rename gate applies only to instructions being
      // renamed this cycle. An already-scheduled instruction has claimed its
      // registers, so evaluating the gate against it (and breaking when free
      // registers fall below its destination count) wrongly blocks scheduling.
      // Renaming maps an unmapped source on its first read, so a repeat of it
      // allocates nothing: count each unmapped source register once.
      const auto& sources = rob_it->source_registers;
      unsigned long sources_to_allocate = 0;
      for (auto src_it = std::begin(sources); src_it != std::end(sources); ++src_it) {
        if (!reg_allocator.isAllocated(*src_it) && std::find(std::begin(sources), src_it, *src_it) == src_it) {
          ++sources_to_allocate;
        }
      }
      if (reg_allocator.count_free_registers() < (sources_to_allocate + rob_it->destination_registers.size())) {
        if (rob_it == std::begin(ROB)) {
          // Nothing older is in flight, and only a retiring write frees a register.
          throw_register_file_too_small(*rob_it, sources_to_allocate + rob_it->destination_registers.size());
        }
        break;
      }
      do_scheduling(*rob_it);
      ++progress;
    }

    if (!rob_it->executed) {
      search_bw.consume();
    }
  }

  return progress;
}

void O3_CPU::do_scheduling(ooo_model_instr& instr)
{
  // Mark register dependencies
  for (auto& src_reg : instr.source_registers) {
    // rename source register
    src_reg = reg_allocator.rename_src_register(src_reg);
  }

  for (auto& dreg : instr.destination_registers) {
    // rename destination register
    dreg = reg_allocator.rename_dest_register(dreg, instr.instr_id);
  }

  instr.scheduled = true;
}

long O3_CPU::execute_instruction()
{
  champsim::bandwidth exec_bw{EXEC_WIDTH};
  champsim::aarch64::issue_window ordering;
  for (auto rob_it = std::begin(ROB); rob_it != std::end(ROB) && exec_bw.has_remaining(); ++rob_it) {
    const bool memory = rob_it->num_mem_ops() != 0;
    const auto op = rob_it->arm_metadata && arm_ordering ? champsim::aarch64::decode_order(rob_it->arm_opcode) : champsim::aarch64::ordering::normal;
    const bool pending_store = !SQ.empty() && SQ.front().instr_id < rob_it->instr_id;
    if (!warmup && arm_ordering && !ordering.admit(op, memory, rob_it->completed, pending_store))
      continue;
    if (rob_it->scheduled && !rob_it->executed && rob_it->ready_time <= current_time) {
      if (!warmup && arm_ordering && use_trace_pa && atomic_lines && memory && atomic_lines->conflicts(cpu, rob_it->arm_memory))
        continue;
      bool ready = std::all_of(std::begin(rob_it->source_registers), std::end(rob_it->source_registers),
                               [&alloc = std::as_const(reg_allocator)](auto srcreg) { return alloc.isValid(srcreg); });
      if (ready && (warmup || !rob_it->arm_metadata ||
                    arm_execution.issue(rob_it->arm_opcode, static_cast<uint64_t>(current_time.time_since_epoch() / clock_period), memory))) {
        if (!warmup && use_trace_pa && atomic_lines && champsim::aarch64::atomic_write(op))
          atomic_lines->reserve(cpu, rob_it->instr_id, rob_it->arm_memory);
        do_execution(*rob_it);
        exec_bw.consume();
      }
    }
  }

  return exec_bw.amount_consumed();
}

void O3_CPU::do_execution(ooo_model_instr& instr)
{
  instr.executed = true;
  auto latency = EXEC_LATENCY;
  if (instr.arm_metadata && arm_execution.enabled())
    latency = arm_execution.latency(instr.arm_opcode, instr.num_mem_ops() != 0) * clock_period;
  instr.ready_time = current_time + (warmup ? champsim::chrono::clock::duration{} : latency);
  if (!warmup && std::any_of(instr.arm_memory.fragments.begin(), instr.arm_memory.fragments.end(), [](const auto& access) { return access.io; }))
    instr.ready_time += mmio_latency * clock_period;

  // Mark LQ entries as ready to translate
  if (!std::empty(instr.source_memory)) {
    // A pipelined load can enter the L1D queue during the last AGU
    // cycle. Keep the full AGU latency for base writeback and completion.
    const bool early = !warmup && instr.arm_metadata && arm_execution.early_load() && instr.destination_memory.empty() &&
                       champsim::aarch64::decode_order(instr.arm_opcode) == champsim::aarch64::ordering::normal;
    for (auto& lq_entry : LQ) {
      if (lq_entry.has_value() && lq_entry->instr_id == instr.instr_id) {
        lq_entry->early_load = early && !lq_entry->io;
        lq_entry->ready_time = lq_entry->early_load ? instr.ready_time - clock_period : instr.ready_time;
      }
    }
  }

  // Mark SQ entries as ready to translate
  if (!std::empty(instr.destination_memory)) {
    for (auto& sq_entry : SQ) {
      if (sq_entry.instr_id == instr.instr_id) {
        sq_entry.ready_time = instr.ready_time;
      }
    }
  }

  if constexpr (champsim::debug_print) {
    fmt::print("[ROB] {} instr_id: {} ready_time: {}\n", __func__, instr.instr_id, instr.ready_time.time_since_epoch() / clock_period);
  }
}

void O3_CPU::do_memory_scheduling(ooo_model_instr& instr)
{
  bool combinable = false;
  if (combine_stores) {
    const bool ordinary = !warmup && instr.arm_metadata && use_trace_pa &&
                          champsim::aarch64::decode_order(instr.arm_opcode) == champsim::aarch64::ordering::normal;
    if (!ordinary || instr.memory_asid() != stores.asid)
      stores.width = 0;
    if (instr.num_mem_ops() != 0) {
      // An unknown address, split operand, device access or ordered
      // instruction breaks the stream, even when it issues out of order.
      if (ordinary && instr.arm_memory.fragments.size() == 1) {
        const auto& op = instr.arm_memory.fragments.front();
        combinable = op.physical && !op.io && op.width != 0;
        if (stores.va != op.va || stores.pa != op.pa || stores.width != op.width)
          stores.width = 0;
      }
      if (!combinable)
        stores.width = 0;
    }
  }
  const auto describe = [&](LSQ_ENTRY& entry, std::size_t i) {
    if (!instr.arm_memory.fragments.empty()) {
      const auto& fragment = instr.arm_memory.fragments.at(i);
      entry.width = fragment.width;
      entry.trace_pa = fragment.pa;
      entry.trace_pa_valid = fragment.physical && use_trace_pa;
      entry.io = fragment.io;
    }
  };
  for (std::size_t index = 0; index < instr.num_loads(); ++index) {
    const auto smem = instr.arm_memory.fragments.empty() ? instr.source_memory.at(index) : instr.arm_memory.fragments.at(index).va;
    auto q_entry = std::find_if_not(std::begin(LQ), std::end(LQ), [](const auto& lq_entry) { return lq_entry.has_value(); });
    CHAMPSIM_ASSERT(q_entry != std::end(LQ));
    q_entry->emplace(smem, instr.instr_id, instr.ip, instr.memory_asid()); // add it to the load queue

    auto& load = q_entry->value();
    describe(load, index);
    if (instr.is_aarch64)
      load.load_token = static_cast<uint64_t>(std::distance(LQ.begin(), q_entry)) + 1;
    if (load.io)
      continue;
    // Stores become ready in FIFO order. Waiting for the youngest overlap
    // also covers earlier ones. Only one fully covering store can bypass L1D.
    for (auto sq_it = SQ.rbegin(); sq_it != SQ.rend(); ++sq_it) {
      const bool physical = sq_it->trace_pa_valid && load.trace_pa_valid;
      if (sq_it->io || (!physical && sq_it->asid != load.asid))
        continue;
      const auto a = (physical ? sq_it->trace_pa : sq_it->virtual_address).to<uint64_t>();
      const auto b = (physical ? load.trace_pa : load.virtual_address).to<uint64_t>();
      if (a <= b ? b - a >= sq_it->width : a - b >= load.width)
        continue;
      load.partial_overlap = a > b || b - a + load.width > sq_it->width;
      if (sq_it->fetch_issued) { // Store already executed
        if (!load.partial_overlap) {
          load.finish(instr);
          note_store_forward(instr, load);
          q_entry->reset();
        }
      } else {
        CHAMPSIM_ASSERT(sq_it->instr_id < instr.instr_id); // The found SQ entry is a prior store
        sq_it->lq_depend_on_me.emplace_back(*q_entry);     // Forward the load when the store finishes
        (*q_entry)->producer_id = sq_it->instr_id;         // The load waits on the store to finish

        if constexpr (champsim::debug_print) {
          fmt::print("[DISPATCH] {} instr_id: {} waits on: {}\n", __func__, instr.instr_id, sq_it->instr_id);
        }
      }
      break;
    }
    // Only a fully forwarded read can be invisible to other observers.
    if (combine_stores && q_entry->has_value() &&
        ((*q_entry)->partial_overlap || (*q_entry)->producer_id == std::numeric_limits<uint64_t>::max()))
      stores.width = 0;
  }

  for (std::size_t index = 0; index < instr.num_stores(); ++index) {
    const auto slot = instr.num_loads() + index;
    const auto dmem = instr.arm_memory.fragments.empty() ? instr.destination_memory.at(index) : instr.arm_memory.fragments.at(slot).va;
    SQ.emplace_back(dmem, instr.instr_id, instr.ip, instr.memory_asid()); // add it to the store queue
    describe(SQ.back(), slot);
    if (combinable) {
      if (!stores.width)
        stores = {SQ.back().virtual_address, SQ.back().trace_pa, SQ.back().asid, SQ.back().width, stores.group + 1};
      SQ.back().store_group = stores.group;
    }
    SQ.back().last_atomic_store = instr.arm_metadata && arm_ordering && index + 1 == instr.num_stores() &&
                                  champsim::aarch64::atomic_write(champsim::aarch64::decode_order(instr.arm_opcode));
  }

  if constexpr (champsim::debug_print) {
    fmt::print("[DISPATCH] {} instr_id: {} loads: {} stores: {} cycle: {}\n", __func__, instr.instr_id, std::size(instr.source_memory),
               std::size(instr.destination_memory), current_time.time_since_epoch() / clock_period);
  }
}

long O3_CPU::operate_lsq()
{
  champsim::bandwidth store_bw{SQ_WIDTH};

  const auto complete_id = std::empty(ROB) ? std::numeric_limits<uint64_t>::max() : ROB.front().instr_id;
  auto do_complete = [time = current_time, finished = LSQ_ENTRY::precedes(complete_id), this](const auto& x) {
    return finished(x) && x.ready_time <= time && this->do_complete_store(x);
  };

  auto unfetched_begin = std::partition_point(std::begin(SQ), std::end(SQ), [](const auto& x) { return x.fetch_issued; });
  auto [fetch_begin, fetch_end] =
      champsim::get_span_p(unfetched_begin, std::end(SQ), store_bw, [time = current_time](const auto& x) { return !x.fetch_issued && x.ready_time <= time; });
  store_bw.consume(std::distance(fetch_begin, fetch_end));
  std::for_each(fetch_begin, fetch_end, [time = current_time, this](auto& sq_entry) {
    this->do_finish_store(sq_entry);
    sq_entry.fetch_issued = true;
    sq_entry.ready_time = time;
  });

  auto [complete_begin, complete_end] = champsim::get_span_p(std::cbegin(SQ), std::cend(SQ), store_bw, do_complete);
  store_bw.consume(std::distance(complete_begin, complete_end));
  SQ.erase(complete_begin, complete_end);

  champsim::bandwidth load_bw{LQ_WIDTH};

  for (auto& lq_entry : LQ) {
    if (load_bw.has_remaining() && lq_entry.has_value() && lq_entry->producer_id == std::numeric_limits<uint64_t>::max() && !lq_entry->fetch_issued
        && (lq_entry->ready_time < current_time || (lq_entry->early_load && lq_entry->ready_time == current_time))) {
      if (lq_entry->io) {
        lq_entry->finish(ROB.begin(), ROB.end());
        lq_entry.reset();
        load_bw.consume();
        continue;
      }
      auto success = execute_load(*lq_entry);
      if (success) {
        load_bw.consume();
        lq_entry->fetch_issued = true;
      }
    }
  }

  return store_bw.amount_consumed() + load_bw.amount_consumed();
}

void O3_CPU::note_store_forward(ooo_model_instr& instr, const LSQ_ENTRY& load) const
{
  // Both dispatch and store completion run after the current cycle's ROB
  // completion check. Multiple forwarded fragments can arrive in parallel.
  if (!warmup && instr.arm_metadata && (arm_execution.store_forward_latency() != 0 || snoops)) {
    auto earliest = current_time + clock_period;
    if (snoops && load.trace_pa_valid)
      earliest = snoops->forward_ready(load.trace_pa, cpu, earliest);
    instr.arm_forward_start = std::max(instr.arm_forward_start, earliest);
  }
}

void O3_CPU::do_finish_store(const LSQ_ENTRY& sq_entry)
{
  if constexpr (champsim::debug_print) {
    fmt::print("[SQ] {} instr_id: {} vaddr: {}\n", __func__, sq_entry.instr_id, sq_entry.virtual_address);
  }

  sq_entry.finish(std::begin(ROB), std::end(ROB));

  // Release dependent loads
  for (std::optional<LSQ_ENTRY>& dependent : sq_entry.lq_depend_on_me) {
    CHAMPSIM_ASSERT(dependent.has_value()); // LQ entry is still allocated
    CHAMPSIM_ASSERT(dependent->producer_id == sq_entry.instr_id);

    if (dependent->partial_overlap) {
      dependent->producer_id = std::numeric_limits<uint64_t>::max();
    } else {
      auto& load = dependent->finish(std::begin(ROB), std::end(ROB));
      note_store_forward(load, *dependent);
      dependent.reset();
    }
  }
}

bool O3_CPU::do_complete_store(const LSQ_ENTRY& sq_entry)
{
  CacheBus::request_type data_packet;
  data_packet.v_address = sq_entry.virtual_address;
  data_packet.trace_pa = sq_entry.trace_pa;
  data_packet.trace_pa_valid = sq_entry.trace_pa_valid;
  data_packet.trace_width = sq_entry.width;
  data_packet.store_group = sq_entry.store_group;
  std::copy(sq_entry.asid.begin(), sq_entry.asid.end(), data_packet.asid);
  data_packet.instr_id = sq_entry.instr_id;
  data_packet.ip = sq_entry.ip;

  if constexpr (champsim::debug_print) {
    fmt::print("[SQ] {} instr_id: {} vaddr: {}\n", __func__, data_packet.instr_id, data_packet.v_address);
  }

  const auto accepted = sq_entry.io || L1D_bus.issue_write(data_packet);
  if (accepted && sq_entry.last_atomic_store && atomic_lines)
    atomic_lines->release(cpu, sq_entry.instr_id);
  return accepted;
}

bool O3_CPU::execute_load(const LSQ_ENTRY& lq_entry)
{
  CacheBus::request_type data_packet;
  data_packet.v_address = lq_entry.virtual_address;
  data_packet.trace_pa = lq_entry.trace_pa;
  data_packet.trace_pa_valid = lq_entry.trace_pa_valid;
  data_packet.trace_width = lq_entry.width;
  std::copy(lq_entry.asid.begin(), lq_entry.asid.end(), data_packet.asid);
  data_packet.instr_id = lq_entry.instr_id;
  if (lq_entry.load_token != 0)
    data_packet.instr_depend_on_me.push_back(lq_entry.load_token);
  data_packet.ip = lq_entry.ip;

  if constexpr (champsim::debug_print) {
    fmt::print("[LQ] {} instr_id: {} vaddr: {}\n", __func__, data_packet.instr_id, data_packet.v_address);
  }

  return L1D_bus.issue_read(data_packet);
}

void O3_CPU::do_complete_execution(ooo_model_instr& instr)
{
  for (auto dreg : instr.destination_registers) {
    // mark physical register's data as valid
    reg_allocator.complete_dest_register(dreg);
  }

  instr.completed = true;
  if (waiting_for_isb && instr.arm_metadata && champsim::aarch64::decode_order(instr.arm_opcode) == champsim::aarch64::ordering::instruction)
    waiting_for_isb = false;

  // A branch has now resolved, out of program order. This is the structural
  // analogue of CBP6's execute-time update (cbp2025/lib/uarchsim.cc:352);
  // ChampSim's own last_branch_result already fired for it back at fetch.
  if (instr.is_branch) {
    impl_branch_execute_resolve(instr.instr_id, instr.ip, instr.branch_target, instr.branch_taken, instr.branch);
  }

  // Deliver the value this instruction's destination register received, where
  // it is knowable. Only a load is unambiguous: its destination register takes
  // the data it read, so require exactly one destination register and at least
  // one source memory operand. Everything else reports "no value", which leaves
  // the register marked unknown by the decode notification -- the correct
  // outcome, since an ALU result is not in the trace.
  //
  // This fires at execute, not fetch, deliberately. Handing a register value to
  // a predictor at fetch would leak the branch outcome: the flags at an x86 jcc
  // determine its direction outright.
  if (!std::empty(instr.destination_registers)) {
    bool has_value = false;
    uint64_t value = 0;
#if CHAMPSIM_TRACE_MEMORY_VALUES
    if (std::size(instr.destination_registers) == 1 && !std::empty(instr.source_memory) && (!instr.is_aarch64 || instr.arm_load_value_valid)) {
      const auto count = instr.is_aarch64 ? static_cast<std::size_t>(instr.source_memory_size[0]) : sizeof(value);
      std::memcpy(&value, std::data(instr.source_memory_value.at(0)), count);
      has_value = true;
    }
#endif
    impl_branch_execute_notify(instr.instr_id, has_value, value);
  }

  if (instr.branch_mispredicted) {
    resume_fetch_after_mispredict();
  }
}

// Restart fetch after a misprediction and charge the frozen interval, penalty
// included, to cycles_on_wrong_path.
void O3_CPU::resume_fetch_after_mispredict()
{
  fetch_resume_time = current_time + BRANCH_MISPREDICT_PENALTY;

  if (fetch_stalled_on_mispredict) {
    sim_stats.cycles_on_wrong_path += static_cast<uint64_t>((fetch_resume_time - fetch_stall_begin) / clock_period);
    fetch_stalled_on_mispredict = false;
  }
}

long O3_CPU::complete_inflight_instruction()
{
  // update ROB entries with completed executions
  champsim::bandwidth complete_bw{EXEC_WIDTH};
  for (auto rob_it = std::begin(ROB); rob_it != std::end(ROB) && complete_bw.has_remaining(); ++rob_it) {
    // The AGU computes the new base independently of the load result.
    if (rob_it->executed && rob_it->arm_base_destination >= 0 && rob_it->ready_time <= current_time) {
      reg_allocator.complete_dest_register(rob_it->destination_registers.at(static_cast<std::size_t>(rob_it->arm_base_destination)));
      rob_it->arm_base_destination = -1;
    }
    if (rob_it->executed && !rob_it->completed && (rob_it->ready_time <= current_time) && rob_it->completed_mem_ops == rob_it->num_mem_ops()) {
      // A forwarded result needs both the load address and the store data.
      // Keep the independent AGU writeback above on its original schedule.
      if (rob_it->arm_forward_start != champsim::chrono::clock::time_point{} &&
          std::max(rob_it->ready_time, rob_it->arm_forward_start) + clock_period * arm_execution.store_forward_latency() > current_time)
        continue;
      do_complete_execution(*rob_it);
      complete_bw.consume();
    }
  }

  return complete_bw.amount_consumed();
}

long O3_CPU::handle_memory_return()
{
  long progress{0};

  for (champsim::bandwidth fetch_bw{FETCH_WIDTH}, l1i_bw{L1I_BANDWIDTH};
       fetch_bw.has_remaining() && l1i_bw.has_remaining() && !L1I_bus.lower_level->returned.empty(); l1i_bw.consume()) {
    auto& l1i_entry = L1I_bus.lower_level->returned.front();

    while (fetch_bw.has_remaining() && !l1i_entry.instr_depend_on_me.empty()) {
      auto fetched = std::find_if(std::begin(IFETCH_BUFFER), std::end(IFETCH_BUFFER), ooo_model_instr::matches_id(l1i_entry.instr_depend_on_me.front()));
      if (fetched != std::end(IFETCH_BUFFER) && fetched->fetch_issued &&
          (use_trace_pa && fetched->arm_fetch_physical
               ? champsim::block_number{fetched->arm_fetch_pa} == champsim::block_number{l1i_entry.address}
               : champsim::block_number{fetched->ip} == champsim::block_number{l1i_entry.v_address})) {
        fetched->fetch_completed = true;
        fetch_bw.consume();
        ++progress;

        if constexpr (champsim::debug_print) {
          fmt::print("[IFETCH] {} instr_id: {} fetch completed\n", __func__, fetched->instr_id);
        }
      }

      l1i_entry.instr_depend_on_me.erase(std::begin(l1i_entry.instr_depend_on_me));
    }

    // remove this entry if we have serviced all of its instructions
    if (l1i_entry.instr_depend_on_me.empty()) {
      L1I_bus.lower_level->returned.pop_front();
      ++progress;
    }
  }

  auto l1d_it = std::begin(L1D_bus.lower_level->returned);
  for (champsim::bandwidth l1d_bw{L1D_BANDWIDTH}; l1d_bw.has_remaining() && l1d_it != std::end(L1D_bus.lower_level->returned); l1d_bw.consume(), ++l1d_it) {
    for (auto& lq_entry : LQ) {
      if (!lq_entry || !lq_entry->fetch_issued)
        continue;
      // A physical alias might still be waiting for a translation or a
      // retry after invalidation. Only the L1D response for this request
      // (or its merged miss) can free its slot, even within one instruction.
      const bool matches = lq_entry->load_token != 0
                               ? std::binary_search(l1d_it->instr_depend_on_me.begin(), l1d_it->instr_depend_on_me.end(), lq_entry->load_token)
                               : champsim::block_number{lq_entry->virtual_address} == champsim::block_number{l1d_it->v_address} &&
                                     std::equal(lq_entry->asid.begin(), lq_entry->asid.end(), l1d_it->asid);
      if (matches) {
        lq_entry->finish(std::begin(ROB), std::end(ROB));
        lq_entry.reset();
        ++progress;
      }
    }
    ++progress;
  }
  L1D_bus.lower_level->returned.erase(std::begin(L1D_bus.lower_level->returned), l1d_it);

  return progress;
}

namespace
{
void count_arm_retirement(cpu_stats& stats, const ooo_model_instr& instr, bool use_pa)
{
  stats.arm.increment(arm_event::instructions);
  stats.arm.increment(instr.arm_kernel ? arm_event::kernel : arm_event::user);
  if (instr.arm_unknown_branch)
    stats.arm.increment(arm_event::unresolved_branches);
  if (use_pa && instr.arm_fetch_physical)
    stats.arm.increment(arm_event::mapped_instructions);
  if (instr.explicit_asid)
    stats.arm.increment(arm_event::explicit_asid);
  for (const auto& access : instr.arm_memory.fragments) {
    stats.arm.increment(access.io ? arm_event::mmio_fragments : (use_pa && access.physical) ? arm_event::physical_fragments : arm_event::fallback_fragments);
  }
  for (auto i = instr.source_memory.size() + instr.destination_memory.size(); i < instr.num_mem_ops(); ++i)
    stats.arm.increment(arm_event::split_accesses);
  if (instr.arm_metadata) {
    stats.arm.increment(arm_event::opcode_records);
    using champsim::aarch64::ordering;
    switch (champsim::aarch64::decode_order(instr.arm_opcode)) {
    case ordering::acquire: stats.arm.increment(arm_event::acquire); break;
    case ordering::release: stats.arm.increment(arm_event::release); break;
    case ordering::fence: stats.arm.increment(arm_event::dmb); break;
    case ordering::sync: stats.arm.increment(arm_event::dsb); break;
    case ordering::instruction: stats.arm.increment(arm_event::isb); break;
    case ordering::exclusive_load: stats.arm.increment(arm_event::exclusive_load); break;
    case ordering::exclusive_store: stats.arm.increment(arm_event::exclusive_store); break;
    case ordering::atomic: stats.arm.increment(arm_event::atomic); break;
    case ordering::clear: stats.arm.increment(arm_event::clrex); break;
    case ordering::normal: break;
    }
  }
}
} // namespace

long O3_CPU::retire_rob()
{
  auto [retire_begin, retire_end] =
      champsim::get_span_p(std::cbegin(ROB), std::cend(ROB), champsim::bandwidth{RETIRE_WIDTH}, [](const auto& x) { return x.completed; });
  CHAMPSIM_ASSERT(std::distance(retire_begin, retire_end) >= 0); // end succeeds begin
  if constexpr (champsim::debug_print) {
    std::for_each(retire_begin, retire_end, [cycle = current_time.time_since_epoch() / clock_period](const auto& x) {
      fmt::print("[ROB] retire_rob instr_id: {} is retired cycle: {}\n", x.instr_id, cycle);
    });
  }

  // commit register writes to backend RAT
  // and recycle the old physical registers
  for (auto rob_it = retire_begin; rob_it != retire_end; ++rob_it) {
    if (rob_it->is_aarch64)
      count_arm_retirement(sim_stats, *rob_it, use_trace_pa);
    for (auto dreg : rob_it->destination_registers) {
      reg_allocator.retire_dest_register(dreg);
    }
  }

  uint64_t cycles = current_time.time_since_epoch() / clock_period;
  handle_event<Event::RETIRE>(cpu, retire_begin, retire_end, cycles);

  auto retire_count = std::distance(retire_begin, retire_end);
  num_retired += retire_count;
  ROB.erase(retire_begin, retire_end);

  return retire_count;
}

void O3_CPU::impl_initialize_branch_predictor() const { branch_module_pimpl->impl_initialize_branch_predictor(); }

void O3_CPU::impl_branch_predictor_final_stats() const { branch_module_pimpl->impl_branch_predictor_final_stats(); }

void O3_CPU::impl_branch_execute_resolve(uint64_t instr_id, champsim::address ip, champsim::address branch_target, bool taken, uint8_t branch_type) const
{
  branch_module_pimpl->impl_branch_execute_resolve(instr_id, ip, branch_target, taken, branch_type);
}

void O3_CPU::impl_branch_decode_notify(uint64_t instr_id, uint8_t arch_dst_reg, bool is_aarch64) const
{
  branch_module_pimpl->impl_branch_decode_notify(instr_id, arch_dst_reg, is_aarch64);
}

void O3_CPU::impl_branch_execute_notify(uint64_t instr_id, bool has_value, uint64_t value) const
{
  branch_module_pimpl->impl_branch_execute_notify(instr_id, has_value, value);
}

void O3_CPU::impl_last_branch_result(champsim::address ip, champsim::address target, bool taken, uint8_t branch_type) const
{
  branch_module_pimpl->impl_last_branch_result(ip, target, taken, branch_type);
}

bool O3_CPU::impl_predict_branch(champsim::address ip, champsim::address predicted_target, bool always_taken, uint8_t branch_type) const
{
  return branch_module_pimpl->impl_predict_branch(ip, predicted_target, always_taken, branch_type);
}

void O3_CPU::impl_initialize_btb() const { btb_module_pimpl->impl_initialize_btb(); }

void O3_CPU::impl_update_btb(champsim::address ip, champsim::address predicted_target, bool taken, uint8_t branch_type) const
{
  btb_module_pimpl->impl_update_btb(ip, predicted_target, taken, branch_type);
}

std::pair<champsim::address, bool> O3_CPU::impl_btb_prediction(champsim::address ip, uint8_t branch_type) const
{
  return btb_module_pimpl->impl_btb_prediction(ip, branch_type);
}

// LCOV_EXCL_START Exclude the following function from LCOV
void O3_CPU::print_deadlock()
{
  fmt::print("DEADLOCK! CPU {} cycle {}\n", cpu, current_time.time_since_epoch() / clock_period);

  auto instr_pack = [period = clock_period, this](const auto& entry) {
    return std::tuple{entry.instr_id, entry.fetch_issued, entry.fetch_completed, entry.scheduled, entry.executed, entry.completed,
                      // Until do_scheduling renames an entry its operands are architectural IDs.
                      entry.scheduled ? std::to_string(reg_allocator.count_reg_dependencies(entry)) : std::string{"-"},
                      entry.num_mem_ops() - entry.completed_mem_ops, entry.ready_time.time_since_epoch() / period};
  };
  std::string_view instr_fmt{
      "instr_id: {} fetch_issued: {} fetch_completed: {} scheduled: {} executed: {} completed: {} num_reg_dependent: {} num_mem_ops: {} event: {}"};
  champsim::range_print_deadlock(IFETCH_BUFFER, "cpu" + std::to_string(cpu) + "_IFETCH", instr_fmt, instr_pack);
  champsim::range_print_deadlock(DECODE_BUFFER, "cpu" + std::to_string(cpu) + "_DECODE", instr_fmt, instr_pack);
  champsim::range_print_deadlock(DISPATCH_BUFFER, "cpu" + std::to_string(cpu) + "_DISPATCH", instr_fmt, instr_pack);
  champsim::range_print_deadlock(ROB, "cpu" + std::to_string(cpu) + "_ROB", instr_fmt, instr_pack);

  // print occupied physical registers
  reg_allocator.print_deadlock();

  // print LQ entry
  auto lq_pack = [period = clock_period](const auto& entry) {
    std::string depend_id{"-"};
    if (entry->producer_id != std::numeric_limits<uint64_t>::max()) {
      depend_id = std::to_string(entry->producer_id);
    }
    return std::tuple{entry->instr_id, entry->virtual_address, entry->fetch_issued, entry->ready_time.time_since_epoch() / period, depend_id};
  };
  std::string_view lq_fmt{"instr_id: {} address: {} fetch_issued: {} event_cycle: {} waits on {}"};

  auto sq_pack = [period = clock_period](const auto& entry) {
    // do_finish_store releases the waiting loads but not these references, so
    // a slot may since be empty or hold a younger load waiting on nothing here.
    std::vector<uint64_t> depend_ids;
    for (const std::optional<LSQ_ENTRY>& lq_entry : entry.lq_depend_on_me) {
      if (lq_entry.has_value() && lq_entry->producer_id == entry.instr_id) {
        depend_ids.push_back(lq_entry->instr_id);
      }
    }
    return std::tuple{entry.instr_id, entry.virtual_address, entry.fetch_issued, entry.ready_time.time_since_epoch() / period, depend_ids};
  };
  std::string_view sq_fmt{"instr_id: {} address: {} fetch_issued: {} event_cycle: {} LQ waiting: {}"};
  champsim::range_print_deadlock(LQ, "cpu" + std::to_string(cpu) + "_LQ", lq_fmt, lq_pack);
  champsim::range_print_deadlock(SQ, "cpu" + std::to_string(cpu) + "_SQ", sq_fmt, sq_pack);
}
// LCOV_EXCL_STOP

LSQ_ENTRY::LSQ_ENTRY(champsim::address addr, champsim::program_ordered<LSQ_ENTRY>::id_type id, champsim::address local_ip, std::array<uint8_t, 2> local_asid)
    : champsim::program_ordered<LSQ_ENTRY>{id}, virtual_address(addr), ip(local_ip), asid(local_asid)
{
}

ooo_model_instr& LSQ_ENTRY::finish(std::deque<ooo_model_instr>::iterator begin, std::deque<ooo_model_instr>::iterator end) const
{
  auto rob_entry = std::partition_point(begin, end, ooo_model_instr::precedes(this->instr_id));
  CHAMPSIM_ASSERT(rob_entry != end);
  finish(*rob_entry);
  return *rob_entry;
}

void LSQ_ENTRY::finish(ooo_model_instr& rob_entry) const
{
  CHAMPSIM_ASSERT(rob_entry.instr_id == this->instr_id);

  ++rob_entry.completed_mem_ops;
  CHAMPSIM_ASSERT(rob_entry.completed_mem_ops <= rob_entry.num_mem_ops());

  if constexpr (champsim::debug_print) {
    fmt::print("[LSQ] {} instr_id: {} full_address: {} remain_mem_ops: {}\n", __func__, instr_id, virtual_address,
               rob_entry.num_mem_ops() - rob_entry.completed_mem_ops);
  }
}

bool CacheBus::issue_read(request_type data_packet)
{
  data_packet.address = data_packet.v_address;
  data_packet.is_translated = false;
  data_packet.cpu = cpu;
  data_packet.type = access_type::LOAD;

  return lower_level->add_rq(data_packet);
}

bool CacheBus::issue_write(request_type data_packet)
{
  data_packet.address = data_packet.v_address;
  data_packet.is_translated = false;
  data_packet.cpu = cpu;
  data_packet.type = access_type::WRITE;
  data_packet.response_requested = false;

  return lower_level->add_wq(data_packet);
}
