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

#include "vmem.h"

#include <stdexcept>
#include <fmt/core.h>

#include "champsim.h"
#include "champsim_assert.h"
#include "dram_controller.h"
#include "util/bits.h"

using namespace champsim::data::data_literals;

namespace
{
champsim::data::bytes validated_pte_page_size(champsim::data::bytes value)
{
  if (value <= 1_kiB || value > champsim::data::bytes{PAGE_SIZE} || !champsim::is_power_of_2(value.count())) {
    throw std::invalid_argument{"virtual memory PTE page size must be a power of two greater than 1 KiB and no larger than PAGE_SIZE"};
  }
  return value;
}

champsim::data::bytes synthetic_capacity(champsim::data::bytes value, uint64_t base)
{
  // Bound the subtraction before converting the unsigned TOML setting to a
  // signed byte count. Both memory backends must see addresses inside DRAM.
  if (base != 0) {
    if (base % PAGE_SIZE != 0 || value.count() <= 0 || base >= static_cast<uint64_t>(value.count()))
      throw std::invalid_argument{"vmem.synthetic_base must be page-aligned and below the simulated DRAM capacity"};
    value -= champsim::data::bytes{static_cast<champsim::data::bytes::rep>(base)};
  }
  if (value <= 1_MiB || ((value - 1_MiB) / PAGE_SIZE).count() == 0) {
    if (base != 0)
      throw std::invalid_argument{"vmem.synthetic_base must leave at least 1 MiB plus one page for synthetic mappings"};
    throw std::invalid_argument{"virtual memory physical capacity must leave at least one allocatable page above 1 MiB"};
  }
  return value;
}
} // namespace

VirtualMemory::VirtualMemory(champsim::data::bytes page_table_page_size, std::size_t page_table_levels, champsim::chrono::clock::duration minor_penalty,
                             champsim::data::bytes physical_capacity_, std::optional<uint64_t> randomization_seed_, uint64_t synthetic_base_,
                             bool shared_page_tables_)
    : randomization_seed(randomization_seed_), physical_capacity(synthetic_capacity(physical_capacity_, synthetic_base_)), synthetic_base(synthetic_base_),
      shared_page_tables(shared_page_tables_), minor_fault_penalty(minor_penalty), pt_levels(page_table_levels),
      pte_page_size(validated_pte_page_size(page_table_page_size)),
      active_pte_page(champsim::address{synthetic_base}),
      next_pte_page(
          champsim::dynamic_extent{champsim::data::bits{LOG2_PAGE_SIZE}, champsim::data::bits{champsim::lg2(champsim::data::bytes{pte_page_size}.count())}}, 0)
{
  if (shared_page_tables && synthetic_base == 0)
    throw std::invalid_argument{"vmem.shared_page_tables requires a nonzero vmem.synthetic_base to separate guest and synthetic pages"};
  champsim::page_number last_vpage{
      champsim::lowest_address_for_size(champsim::data::bytes{PAGE_SIZE + champsim::ipow(pte_page_size.count(), static_cast<unsigned>(pt_levels))})};
  champsim::data::bits required_bits{LOG2_PAGE_SIZE + champsim::lg2(last_vpage.to<uint64_t>())};
  if (required_bits > champsim::address::bits) {
    fmt::print(stderr, "[VMEM] WARNING: virtual memory configuration would require {} bits of addressing.\n", required_bits); // LCOV_EXCL_LINE
  }
  if (required_bits > champsim::data::bits{champsim::lg2(physical_capacity.count())}) {
    fmt::print(stderr, "[VMEM] WARNING: physical memory size is smaller than virtual memory size.\n"); // LCOV_EXCL_LINE
  }
  populate_pages();
  shuffle_pages();
}

VirtualMemory::VirtualMemory(champsim::data::bytes page_table_page_size, std::size_t page_table_levels, champsim::chrono::clock::duration minor_penalty,
                             champsim::data::bytes physical_capacity_)
    : VirtualMemory(page_table_page_size, page_table_levels, minor_penalty, physical_capacity_, {})
{
}

VirtualMemory::VirtualMemory(champsim::data::bytes page_table_page_size, std::size_t page_table_levels, champsim::chrono::clock::duration minor_penalty,
                             MEMORY_CONTROLLER& dram_, std::optional<uint64_t> randomization_seed_)
    : VirtualMemory(page_table_page_size, page_table_levels, minor_penalty, dram_.size(), randomization_seed_)
{
}

VirtualMemory::VirtualMemory(champsim::data::bytes page_table_page_size, std::size_t page_table_levels, champsim::chrono::clock::duration minor_penalty,
                             MEMORY_CONTROLLER& dram_)
    : VirtualMemory(page_table_page_size, page_table_levels, minor_penalty, dram_, {})
{
}

void VirtualMemory::validate_trace_pa(champsim::address pa, unsigned width) const
{
  const auto start = pa.to<uint64_t>();
  if (synthetic_base != 0 && (start >= synthetic_base || width > synthetic_base - start)) {
    throw std::runtime_error{fmt::format("guest PA {:#x} ({} bytes) exceeds the guest range below vmem.synthetic_base={:#x}. "
                                         "increase the boundary and simulated DRAM capacity or disable address partitioning",
                                         start, width, synthetic_base)};
  }
}

void VirtualMemory::observe_trace_mapping(uint32_t cpu, uint16_t asid, champsim::address va, champsim::address pa)
{
  if (!shared_page_tables)
    return;
  const champsim::page_number vpn{va}, ppn{pa};
  if (champsim::page_offset{va} != champsim::page_offset{pa})
    throw std::runtime_error{"vmem.shared_page_tables requires matching guest VA and PA page offsets"};
  const auto [entry, inserted] = trace_pages.try_emplace(std::pair{asid, vpn}, ppn);
  if (!inserted && entry->second != ppn)
    throw std::runtime_error{fmt::format("vmem.shared_page_tables: conflicting guest PA for ASID {} VA {:#x} on CPU {}", asid, va.to<uint64_t>(), cpu)};
  traced_by_cpu.emplace(cpu, asid, vpn);
}

bool VirtualMemory::shares_page_table(uint32_t cpu, uint16_t asid, champsim::page_number page) const
{
  return shared_page_tables && traced_by_cpu.count({cpu, asid, page}) != 0;
}

void VirtualMemory::populate_pages()
{
  ppage_free_list.resize(((physical_capacity - 1_MiB) / PAGE_SIZE).count());
  const auto reserved = std::max<champsim::data::mebibytes>(champsim::data::bytes{PAGE_SIZE}, 1_MiB);
  champsim::page_number base_address{champsim::address{synthetic_base} + champsim::data::bytes{reserved}};
  for (auto it = ppage_free_list.begin(); it != ppage_free_list.end(); it++) {
    *it = base_address;
    base_address++;
  }
}

void VirtualMemory::shuffle_pages()
{
  if (randomization_seed.has_value())
    std::shuffle(ppage_free_list.begin(), ppage_free_list.end(), std::mt19937_64{randomization_seed.value()});
}

champsim::dynamic_extent VirtualMemory::extent(std::size_t level) const
{
  const champsim::data::bits lower{LOG2_PAGE_SIZE + champsim::lg2(pte_page_size.count()) * (level - 1)};
  const auto size = static_cast<std::size_t>(champsim::lg2(pte_page_size.count()));
  return champsim::dynamic_extent{lower, size};
}

champsim::data::bits VirtualMemory::shamt(std::size_t level) const { return extent(level).lower; }

uint64_t VirtualMemory::get_offset(champsim::address vaddr, std::size_t level) const { return champsim::address_slice{extent(level), vaddr}.to<uint64_t>(); }

uint64_t VirtualMemory::get_offset(champsim::page_number vaddr, std::size_t level) const { return get_offset(champsim::address{vaddr}, level); }

champsim::page_number VirtualMemory::ppage_front() const
{
  if (ppage_free_list.empty() && synthetic_base != 0)
    throw std::runtime_error{"vmem.synthetic_base partition exhausted. Increase simulated DRAM capacity or lower the boundary above all guest addresses."};
  CHAMPSIM_ASSERT(available_ppages() > 0);
  return ppage_free_list.front();
}

void VirtualMemory::ppage_pop()
{
  ppage_free_list.pop_front();
  if (available_ppages() == 0 && synthetic_base == 0) {
    fmt::print(stderr, "[VMEM] WARNING: Out of physical memory, freeing ppages\n");
    populate_pages();
    shuffle_pages();
  }
}

std::size_t VirtualMemory::available_ppages() const { return (ppage_free_list.size()); }

std::pair<champsim::page_number, champsim::chrono::clock::duration> VirtualMemory::va_to_pa(uint32_t cpu_num, champsim::page_number vaddr, uint16_t asid)
{
  const auto key = std::tuple{cpu_num, asid, vaddr};
  if (ppage_free_list.empty()) {
    if (auto it = vpage_to_ppage_map.find(key); it != vpage_to_ppage_map.end())
      return {it->second, champsim::chrono::clock::duration::zero()};
  }
  auto [ppage, fault] = vpage_to_ppage_map.try_emplace(key, ppage_front());

  // this vpage doesn't yet have a ppage mapping
  if (fault) {
    ppage_pop();
  }

  auto penalty = fault ? minor_fault_penalty : champsim::chrono::clock::duration::zero();

  if constexpr (champsim::debug_print) {
    fmt::print("[VMEM] {} paddr: {} vpage: {} fault: {}\n", __func__, ppage->second, champsim::page_number{vaddr}, fault);
  }

  return std::pair{ppage->second, penalty};
}

std::pair<champsim::address, champsim::chrono::clock::duration> VirtualMemory::get_pte_pa(uint32_t cpu_num, champsim::page_number vaddr, std::size_t level,
                                                                                     uint16_t asid)
{
  champsim::dynamic_extent pte_table_entry_extent{champsim::address::bits, shamt(level + 1)};
  // Only the synthetic table frames are shared. Fallback data pages remain per CPU.
  const bool shared = shares_page_table(cpu_num, asid, vaddr);
  const auto key = std::tuple{shared, shared ? 0u : cpu_num, asid, level, champsim::address_slice{pte_table_entry_extent, vaddr}};
  // With a hard upper bound, acquire the next table frame on first use.
  // Using the last slot or revisiting an existing PTE must still succeed.
  if (synthetic_base != 0 && !page_table.empty() && next_pte_page.to<uint64_t>() == 0 && page_table.find(key) == page_table.end()) {
    active_pte_page = ppage_front();
    ppage_pop();
  }
  auto [ppage, fault] = page_table.try_emplace(key, champsim::splice(active_pte_page, next_pte_page));

  // this PTE doesn't yet have a mapping
  if (fault) {
    next_pte_page++;
    if (synthetic_base == 0 && champsim::page_offset{next_pte_page} == champsim::page_offset{0}) {
      active_pte_page = ppage_front();
      ppage_pop();
    }
  }

  auto offset = get_offset(vaddr, level);
  champsim::address paddr{
      champsim::splice(ppage->second, champsim::address_slice{champsim::dynamic_extent{champsim::data::bits{champsim::lg2(pte_entry::byte_multiple)},
                                                                                       static_cast<std::size_t>(champsim::lg2(pte_page_size.count()))},
                                                              offset})};
  if constexpr (champsim::debug_print) {
    fmt::print("[VMEM] {} paddr: {} vaddr: {} pt_page_offset: {} translation_level: {} fault: {}\n", __func__, paddr, vaddr, offset, level, fault);
  }

  auto penalty = minor_fault_penalty;
  if (!fault) {
    penalty = champsim::chrono::clock::duration::zero();
  }

  return {paddr, penalty};
}
