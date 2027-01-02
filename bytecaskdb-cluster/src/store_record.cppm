// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Gustavo Amigo
//
// Writing the record of a stopped cluster: the operator's two steps, which
// Node::make_record and Node::recover_record are. Internal to the package.

module;

#include <bytecask_cluster.hpp>

#include <algorithm>
#include <chrono>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

export module bytecask.cluster.store_record;

import bytecask.cluster.term_record;

export namespace bytecask::cluster {

// How long these calls try before they throw StoreAway.
inline constexpr std::chrono::milliseconds kStoreTimeout{
    std::chrono::seconds{30}};

// The store did not answer in time. A swap that was sent may still be carried
// out: no node may be started before the same call has returned.
class StoreAway : public std::runtime_error {
public:
  StoreAway();
  StoreAway(const StoreAway&) = default;
  auto operator=(const StoreAway&) -> StoreAway& = default;
  ~StoreAway() override;
};

// Creates the record that first_record() gives, and throws what it throws. Does
// nothing if that record is there, and throws std::runtime_error if another is.
void make_record(TermStore& store, std::string leader,
                 std::vector<std::string> members, RecordStart start = {},
                 std::chrono::milliseconds timeout = kStoreTimeout);

// Raises the term and names `leader` in one swap. Called again, it raises the
// term again. Throws std::runtime_error if there is no record, or if somebody
// else changes it meanwhile: then the cluster is not stopped. Throws
// std::invalid_argument if `leader` is no member.
void recover_record(TermStore& store, std::string leader,
                    std::chrono::milliseconds timeout = kStoreTimeout);

// Both of the above, once they know what to write: stores `next` at `version`
// (empty: there is no record), and returns when it is the record. Throws
// std::runtime_error if the record has become another one.
void replace_record(TermStore& store, const std::string& version,
                    const TermRecord& next,
                    std::chrono::milliseconds timeout = kStoreTimeout);

}  // namespace bytecask::cluster

namespace bytecask::cluster {

namespace {

using std::chrono::milliseconds;
using std::chrono::steady_clock;

// Repeats a call to the store until it has an answer or the time is up.
class Attempts {
public:
  explicit Attempts(milliseconds timeout)
      : deadline_{steady_clock::now() +
                  std::clamp(timeout, milliseconds{0}, kLongest)} {}

  // The timeout of the next call. At least one is made.
  [[nodiscard]] auto left() const -> milliseconds {
    const auto left = std::chrono::duration_cast<milliseconds>(
        deadline_ - steady_clock::now());
    return std::clamp(left, milliseconds{1}, kLongestCall);
  }

  // After a call without an answer.
  void wait() {
    if (steady_clock::now() + pause_ >= deadline_) throw StoreAway{};
    std::this_thread::sleep_for(pause_);
    pause_ = std::min(pause_ * 2, kLongestPause);
  }

private:
  // Longer than anybody waits, and short enough to be added to a time.
  static constexpr milliseconds kLongest{std::chrono::hours{24}};
  static constexpr milliseconds kLongestCall{5000};
  static constexpr milliseconds kLongestPause{1000};
  steady_clock::time_point deadline_;
  milliseconds pause_{10};
};

auto read_record(TermStore& store, Attempts& attempts) -> TermStore::Entry {
  for (;;) {
    if (auto entry = store.read(attempts.left())) return *std::move(entry);
    attempts.wait();
  }
}

// After an Unknown the same swap is sent until it is Yes or No: a late copy of it
// can do nothing then.
void settle(TermStore& store, const std::string& version, const TermRecord& next,
            Attempts& attempts) {
  for (;;) {
    switch (store.swap(version, next, attempts.left())) {
      case TermStore::Swapped::Yes:
        return;
      case TermStore::Swapped::No:
        // An earlier copy may have been carried out.
        if (read_record(store, attempts).record == next) return;
        throw std::runtime_error{
            "term record: it was changed by another process"};
      case TermStore::Swapped::Unknown:
        attempts.wait();
        break;
    }
  }
}

}  // namespace

StoreAway::StoreAway()
    : std::runtime_error{
          "term record: the store does not answer, and a swap that was sent may "
          "still be carried out"} {}

StoreAway::~StoreAway() = default;

void make_record(TermStore& store, std::string leader,
                 std::vector<std::string> members, RecordStart start,
                 milliseconds timeout) {
  const auto first = first_record(std::move(leader), std::move(members), start);
  Attempts attempts{timeout};
  const auto there = read_record(store, attempts);
  if (there.version.empty()) {
    settle(store, there.version, first, attempts);
  } else if (there.record != first) {
    throw std::runtime_error{"term record: there is another one"};
  }
}

void recover_record(TermStore& store, std::string leader, milliseconds timeout) {
  Attempts attempts{timeout};
  const auto there = read_record(store, attempts);
  if (there.version.empty()) {
    throw std::runtime_error{"term record: there is none"};
  }
  settle(store, there.version, recovered(there.record, std::move(leader)),
         attempts);
}

void replace_record(TermStore& store, const std::string& version,
                    const TermRecord& next, milliseconds timeout) {
  Attempts attempts{timeout};
  settle(store, version, next, attempts);
}

}  // namespace bytecask::cluster
