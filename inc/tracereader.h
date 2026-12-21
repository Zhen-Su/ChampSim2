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

#ifndef TRACEREADER_H
#define TRACEREADER_H

#include <algorithm>
#include <array>
#include <deque>
#include <iterator>
#include <memory>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>

#include "instruction.h"
#include "util/detect.h"

namespace champsim
{
class tracereader
{
  static uint64_t instr_unique_id; // NOLINT(cppcoreguidelines-avoid-non-const-global-variables)
  struct reader_concept {
    virtual ~reader_concept() = default;
    virtual ooo_model_instr operator()() = 0;
    [[nodiscard]] virtual bool eof() const = 0;
    [[nodiscard]] virtual uint64_t reopens() const = 0;
  };

  template <typename T>
  struct reader_model final : public reader_concept {
    T intern_;
    reader_model(T&& val) : intern_(std::move(val)) {}

    template <typename U>
    using has_eof = decltype(std::declval<U>().eof());
    template <typename U>
    using has_reopens = decltype(std::declval<const U&>().reopens());

    ooo_model_instr operator()() override { return intern_(); }
    [[nodiscard]] bool eof() const override
    {
      if constexpr (champsim::is_detected_v<has_eof, T>) {
        return intern_.eof();
      }
      return false; // If an eof() member function is not provided, assume the trace never ends.
    }
    [[nodiscard]] uint64_t reopens() const override
    {
      if constexpr (champsim::is_detected_v<has_reopens, T>)
        return intern_.reopens();
      return 0;
    }
  };

  std::unique_ptr<reader_concept> pimpl_;
  bool single_pass_;

public:
  template <typename T, std::enable_if_t<!std::is_same_v<tracereader, T>, bool> = true>
  tracereader(T&& val, bool single_pass = false) : pimpl_(std::make_unique<reader_model<T>>(std::forward<T>(val))), single_pass_(single_pass)
  {
  }

  auto operator()()
  {
    auto retval = (*pimpl_)();
    retval.instr_id = instr_unique_id++;
    return retval;
  }

  [[nodiscard]] auto eof() const { return pimpl_->eof(); }
  [[nodiscard]] auto reopens() const { return pimpl_->reopens(); }
  [[nodiscard]] bool single_pass() const { return single_pass_; }
};

template <typename T, typename F>
class bulk_tracereader
{
  static_assert(std::is_trivial_v<T>);
  static_assert(std::is_standard_layout_v<T>);

  uint8_t cpu;
  bool eof_ = false;
  std::string source = "<stream>";
  F trace_file;

  constexpr static std::size_t buffer_size = 128;
  constexpr static std::size_t refresh_thresh = 1;
  std::deque<ooo_model_instr> instr_buffer;

  // Keep the large trace-refill buffer out of operator() so the
  // per-instruction path does not allocate and probe that frame on every call.
#if defined(__clang__) || defined(__GNUC__)
  __attribute__((noinline))
#endif
  void
  refill();

public:
  ooo_model_instr operator()();

  bulk_tracereader(uint8_t cpu_idx, std::string tf) : cpu(cpu_idx), source(std::move(tf)), trace_file(source) {}
  bulk_tracereader(uint8_t cpu_idx, F&& file) : cpu(cpu_idx), trace_file(std::move(file)) {}

  // The last record has no successor, but must still be returned once.
  [[nodiscard]] bool eof() const { return eof_ && instr_buffer.empty(); }
};

ooo_model_instr apply_branch_target(ooo_model_instr branch, const ooo_model_instr& target);

template <typename It>
void set_branch_targets(It begin, It end)
{
  if (begin == end) {
    return;
  }
  // The helper reads the next instruction without modifying it. A forward
  // pass therefore preserves the original adjacent pairs and final lookahead.
  for (auto next = std::next(begin); next != end; ++begin, ++next) {
    *begin = apply_branch_target(std::move(*begin), *next);
  }
}

template <typename T, typename F>
void bulk_tracereader<T, F>::refill()
{
  std::array<T, buffer_size - refresh_thresh> trace_read_buf;
  std::size_t bytes_read;

  // Read through the character representation of the trivial trace records.
  trace_file.read(reinterpret_cast<char*>(std::data(trace_read_buf)), std::size(trace_read_buf) * sizeof(T));
  bytes_read = static_cast<std::size_t>(trace_file.gcount());
  eof_ = trace_file.eof();
  if (!eof_ && bytes_read != std::size(trace_read_buf) * sizeof(T))
    throw std::runtime_error{"trace '" + source + "': input read failed"};
  if (bytes_read % sizeof(T) != 0)
    throw std::runtime_error{"trace '" + source + "': partial record at EOF (" + std::to_string(bytes_read % sizeof(T)) + " of " + std::to_string(sizeof(T)) +
                             " bytes)"};
  if (bytes_read == 0 && instr_buffer.empty())
    throw std::runtime_error{"trace '" + source + "': empty input"};

  // Inflate trace format into core model instructions
  auto begin = std::begin(trace_read_buf);
  auto end = std::next(begin, bytes_read / sizeof(T));
  std::transform(begin, end, std::back_inserter(instr_buffer), [cpu = this->cpu](const T& t) { return ooo_model_instr{cpu, t}; });

  // Set branch targets
  set_branch_targets(std::begin(instr_buffer), std::end(instr_buffer));
}

template <typename T, typename F>
ooo_model_instr bulk_tracereader<T, F>::operator()()
{
  if (std::size(instr_buffer) <= refresh_thresh) {
    if (!eof_)
      refill();
    else if (instr_buffer.empty())
      throw std::runtime_error{"trace '" + source + "': read past EOF"};
  }

  auto retval = std::move(instr_buffer.front());
  instr_buffer.pop_front();

  return retval;
}

std::string get_fptr_cmd(std::string_view fname);

// True when the first record of this v2 trace declares an explicit branch type
// (or the source cannot be probed without consuming its input). See the
// definition in tracereader.cc for why this is outside bulk_tracereader.
bool v2_trace_declares_branch_type(const std::string& fname);
} // namespace champsim

champsim::tracereader get_tracereader(const std::string& fname, uint8_t cpu, bool is_cloudsuite, bool repeat, unsigned trace_version = 1);

#endif
