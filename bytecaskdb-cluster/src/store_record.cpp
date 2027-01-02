// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Gustavo Amigo

#include "store_record.h"

#include "term_record.h"

#include <algorithm>
#include <thread>
#include <utility>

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
