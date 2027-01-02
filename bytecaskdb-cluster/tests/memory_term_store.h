// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Gustavo Amigo
//
// A TermStore in memory, which can be told to fail. For tests and simulations.

#pragma once

#include <bytecask_cluster.hpp>

#include <chrono>
#include <cstdint>
#include <deque>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace bytecask::cluster {

class MemoryTermStore : public TermStore {
public:
  // What happens to one call. The caller has no answer in any case.
  enum class Fault : std::uint8_t {
    RequestLost,
    AnswerLost,  // a swap is carried out
    Late,        // a swap is carried out by deliver_late(), if it still can be
  };

  auto read(std::chrono::milliseconds) -> std::optional<Entry> override {
    const std::lock_guard<std::mutex> lock{mutex_};
    if (next_fault()) return std::nullopt;
    return entry_;
  }

  auto swap(const std::string& version, const TermRecord& next,
            std::chrono::milliseconds) -> Swapped override {
    const std::lock_guard<std::mutex> lock{mutex_};
    if (const auto fault = next_fault()) {
      if (*fault == Fault::AnswerLost) (void)store(version, next);
      if (*fault == Fault::Late) late_.emplace_back(version, next);
      return Swapped::Unknown;
    }
    return store(version, next) ? Swapped::Yes : Swapped::No;
  }

  // The next calls, reads too, fail like this, one after the other.
  void fail_next(std::vector<Fault> faults) {
    const std::lock_guard<std::mutex> lock{mutex_};
    faults_.insert(faults_.end(), faults.begin(), faults.end());
  }

  // How many of the late swaps were carried out.
  auto deliver_late() -> int {
    const std::lock_guard<std::mutex> lock{mutex_};
    auto stored = 0;
    for (const auto& [version, next] : std::exchange(late_, {})) {
      if (store(version, next)) ++stored;
    }
    return stored;
  }

  // The record is lost. Versions go on.
  void lose_record() {
    const std::lock_guard<std::mutex> lock{mutex_};
    entry_ = {};
  }

private:
  auto next_fault() -> std::optional<Fault> {
    if (faults_.empty()) return std::nullopt;
    const auto fault = faults_.front();
    faults_.pop_front();
    return fault;
  }

  auto store(const std::string& version, const TermRecord& next) -> bool {
    if (version != entry_.version) return false;
    entry_ = {next, std::to_string(++swaps_)};
    return true;
  }

  std::mutex mutex_;
  Entry entry_;
  std::uint64_t swaps_{0};
  std::deque<Fault> faults_;
  std::vector<std::pair<std::string, TermRecord>> late_;
};

}  // namespace bytecask::cluster
