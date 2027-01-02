// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Gustavo Amigo
//
// The conformance checks for a TermStore, on the one in memory and on stores that
// each break a rule; and the two calls that write the record of a stopped cluster.

#include "memory_term_store.h"
#include "term_store_conformance.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

import bytecask.cluster.store_record;
import bytecask.cluster.term_record;

using namespace bytecask;
using namespace bytecask::cluster;
using namespace std::chrono_literals;
using Fault = MemoryTermStore::Fault;
using Swapped = TermStore::Swapped;

namespace {

template <typename Store>
class InMemory : public StoreUnderTest {
public:
  auto client() -> std::shared_ptr<TermStore> override { return store_; }
  auto delete_record() -> bool override {
    store_->lose_record();
    return true;
  }
  auto lose_next_answer() -> bool override {
    store_->fail_next({Fault::AnswerLost});
    return true;
  }
  auto lose_next_request() -> bool override {
    store_->fail_next({Fault::RequestLost});
    return true;
  }

private:
  std::shared_ptr<Store> store_ = std::make_shared<Store>();
};

template <typename Store>
auto failures_of() -> std::vector<std::string> {
  return check_term_store([] { return std::make_unique<InMemory<Store>>(); })
      .failures;
}

// Has an answer to every other call only. Breaks no rule.
class OftenAway : public MemoryTermStore {
public:
  auto read(std::chrono::milliseconds timeout) -> std::optional<Entry> override {
    if (++calls_ % 2 == 0) return std::nullopt;
    return MemoryTermStore::read(timeout);
  }
  auto swap(const std::string& version, const TermRecord& next,
            std::chrono::milliseconds timeout) -> Swapped override {
    const auto answer = MemoryTermStore::swap(version, next, timeout);
    return ++swaps_ % 2 == 0 ? Swapped::Unknown : answer;
  }

private:
  std::atomic<int> calls_{0};
  std::atomic<int> swaps_{0};
};

// Cannot make a store fail when it is told to.
class WithoutHooks : public StoreUnderTest {
public:
  auto client() -> std::shared_ptr<TermStore> override { return store_; }

private:
  std::shared_ptr<MemoryTermStore> store_ = std::make_shared<MemoryTermStore>();
};

template <typename Store>
auto breaks(const std::string& rule) -> bool {
  const auto failures = failures_of<Store>();
  return std::ranges::find(failures, rule) != failures.end();
}

// Does not compare the version. Slow, so that clients overtake each other.
class NoCompare : public MemoryTermStore {
public:
  auto swap(const std::string& version, const TermRecord& next,
            std::chrono::milliseconds timeout) -> Swapped override {
    std::this_thread::sleep_for(100us);
    const auto there = read(timeout);
    if (!there) return Swapped::Unknown;
    if (version.empty() != there->version.empty()) return Swapped::No;
    return MemoryTermStore::swap(there->version, next, timeout);
  }
};

// Answers a read with what the one before it found.
class StaleRead : public MemoryTermStore {
public:
  auto read(std::chrono::milliseconds timeout) -> std::optional<Entry> override {
    auto now = MemoryTermStore::read(timeout);
    const std::lock_guard<std::mutex> lock{mutex_};
    std::swap(now, last_);
    return now ? now : last_;
  }

private:
  std::mutex mutex_;
  std::optional<Entry> last_;
};

// Uses the term as the version.
class VersionFromContent : public MemoryTermStore {
public:
  auto read(std::chrono::milliseconds timeout) -> std::optional<Entry> override {
    auto entry = MemoryTermStore::read(timeout);
    if (entry && !entry->version.empty()) {
      entry->version = std::to_string(entry->record.term);
    }
    return entry;
  }
  auto swap(const std::string& version, const TermRecord& next,
            std::chrono::milliseconds timeout) -> Swapped override {
    const std::lock_guard<std::mutex> lock{mutex_};
    const auto there = MemoryTermStore::read(timeout);
    if (!there) return Swapped::Unknown;
    const auto shown = there->version.empty()
                           ? std::string{}
                           : std::to_string(there->record.term);
    if (shown != version) return Swapped::No;
    return MemoryTermStore::swap(there->version, next, timeout);
  }

private:
  std::mutex mutex_;
};

// Counts the swaps of a record, and begins again with a new one: what etcd calls
// the version of a key.
class VersionOfKey : public MemoryTermStore {
public:
  auto read(std::chrono::milliseconds timeout) -> std::optional<Entry> override {
    auto entry = MemoryTermStore::read(timeout);
    if (entry && !entry->version.empty()) {
      entry->version = std::to_string(std::stoull(entry->version) - before_);
    }
    return entry;
  }
  auto swap(const std::string& version, const TermRecord& next,
            std::chrono::milliseconds timeout) -> Swapped override {
    if (version.empty()) return MemoryTermStore::swap(version, next, timeout);
    return MemoryTermStore::swap(std::to_string(std::stoull(version) + before_),
                                 next, timeout);
  }
  void lose_record() {
    before_ = std::stoull(MemoryTermStore::read(1ms)->version);
    MemoryTermStore::lose_record();
  }

private:
  std::atomic<std::uint64_t> before_{0};
};

// Keeps a marker's id as a JSON number, that is a double.
class RoundsNumbers : public MemoryTermStore {
public:
  auto swap(const std::string& version, const TermRecord& next,
            std::chrono::milliseconds timeout) -> Swapped override {
    auto rounded = next;
    for (auto& [term, marker] : rounded.markers) marker.id &= ~std::uint64_t{0x7FF};
    return MemoryTermStore::swap(version, rounded, timeout);
  }
};

// Says No when it does not know.
class UnknownIsNo : public MemoryTermStore {
public:
  auto swap(const std::string& version, const TermRecord& next,
            std::chrono::milliseconds timeout) -> Swapped override {
    const auto answer = MemoryTermStore::swap(version, next, timeout);
    return answer == Swapped::Unknown ? Swapped::No : answer;
  }
};

auto record_in(MemoryTermStore& store) -> TermRecord {
  const auto entry = store.read(1ms);
  REQUIRE(entry);
  return entry->record;
}

auto three() -> std::vector<std::string> { return {"a", "b", "c"}; }

}  // namespace

TEST_CASE("The TermStore in memory passes the conformance checks",
          "[cluster][term_store]") {
  const auto report =
      check_term_store([] { return std::make_unique<InMemory<MemoryTermStore>>(); });
  CHECK(report.failures == std::vector<std::string>{});
  CHECK(report.skipped.empty());
}

TEST_CASE("A TermStore that is often without an answer passes the conformance checks",
          "[cluster][term_store]") {
  const auto report =
      check_term_store([] { return std::make_unique<InMemory<OftenAway>>(); });
  CHECK(report.failures == std::vector<std::string>{});
  CHECK(report.skipped.empty());
}

TEST_CASE("The TermStore conformance checks report what they skipped",
          "[cluster][term_store]") {
  const auto report =
      check_term_store([] { return std::make_unique<WithoutHooks>(); });
  CHECK(report.failures == std::vector<std::string>{});
  CHECK(report.skipped.size() == 3);
}

TEST_CASE("The TermStore conformance checks find a store that breaks a rule",
          "[cluster][term_store]") {
  CHECK(breaks<NoCompare>("a second swap on one version is refused"));
  CHECK(breaks<NoCompare>("of the swaps on one version one returns Yes"));
  CHECK(breaks<StaleRead>("a read shows every swap that has returned Yes"));
  CHECK(breaks<VersionFromContent>(
      "the version of an earlier record with the same content is refused"));
  CHECK(breaks<VersionOfKey>(
      "a new record: a swap at the version of a deleted one is refused"));
  CHECK(breaks<RoundsNumbers>("a record is read as it was stored"));
  CHECK(breaks<UnknownIsNo>("a swap without an answer returns Unknown"));
}

TEST_CASE("make_record writes the first record once", "[cluster][term_store]") {
  MemoryTermStore store;
  const auto first = first_record("b", three(), {.first_term = 7, .first_node_number = 4});

  SECTION("and does nothing if it is there") {
    make_record(store, "b", three(), {.first_term = 7, .first_node_number = 4});
    CHECK(record_in(store) == first);
    const auto version = store.read(1ms)->version;
    make_record(store, "b", three(), {.first_term = 7, .first_node_number = 4});
    CHECK(store.read(1ms)->version == version);
  }
  SECTION("and throws if another one is there") {
    make_record(store, "b", three(), {.first_term = 7, .first_node_number = 4});
    CHECK_THROWS_AS(make_record(store, "a", three()), std::runtime_error);
    CHECK_THROWS_AS(make_record(store, "b", {"b", "a", "c"},
                                {.first_term = 7, .first_node_number = 4}),
                    std::runtime_error);
    CHECK(record_in(store) == first);
  }
  SECTION("though the first reads have no answer") {
    store.fail_next({Fault::RequestLost, Fault::RequestLost});
    make_record(store, "b", three(), {.first_term = 7, .first_node_number = 4});
    CHECK(record_in(store) == first);
  }
  SECTION("and nothing for values it refuses") {
    CHECK_THROWS_AS(make_record(store, "d", three()), std::invalid_argument);
    CHECK(store.read(1ms)->version.empty());
  }
}

TEST_CASE("recover_record raises the term, names the leader and changes nothing else",
          "[cluster][term_store]") {
  MemoryTermStore store;
  CHECK_THROWS_AS(recover_record(store, "a"), std::runtime_error);

  auto before = first_record("a", three(), {});
  before.term = 9;
  before.markers = {{1, {1, 11}}, {9, {20, 99}}};
  before.previous = {"a", "b"};
  before.node_numbers["gone"] = 4;
  before.next_node_number = 5;
  replace_record(store, "", before);

  auto after = before;
  after.term = 10;
  after.leader = "c";

  SECTION("in one swap") {
    recover_record(store, "c");
    CHECK(record_in(store) == after);
    CHECK(store.read(1ms)->version == "2");
  }
  SECTION("and throws if the leader is no member") {
    CHECK_THROWS_AS(recover_record(store, "gone"), std::invalid_argument);
    CHECK(record_in(store) == before);
  }
}

TEST_CASE("A record is written once though the store loses calls",
          "[cluster][term_store]") {
  MemoryTermStore store;
  const auto first = first_record("a", three(), {});
  const auto next = recovered(first, "b");
  replace_record(store, "", first);

  SECTION("the answer") {
    store.fail_next({Fault::AnswerLost});
    replace_record(store, "1", next);
  }
  SECTION("the request") {
    store.fail_next({Fault::RequestLost, Fault::RequestLost});
    replace_record(store, "1", next);
  }
  SECTION("the answer, and the read after it") {
    store.fail_next({Fault::AnswerLost, Fault::AnswerLost});
    replace_record(store, "1", next);
  }
  SECTION("a copy of the swap comes late") {
    store.fail_next({Fault::Late});
    replace_record(store, "1", next);
    CHECK(store.deliver_late() == 0);
  }
  CHECK(record_in(store) == next);
  CHECK(store.read(1ms)->version == "2");
}

TEST_CASE("The longest timeout is one that can be waited for",
          "[cluster][term_store]") {
  MemoryTermStore store;
  store.fail_next({Fault::RequestLost});
  make_record(store, "a", three(), {}, std::chrono::milliseconds::max());
  CHECK(record_in(store) == first_record("a", three(), {}));
}

TEST_CASE("Writing the record fails loudly", "[cluster][term_store]") {
  MemoryTermStore store;
  const auto first = first_record("a", three(), {});
  replace_record(store, "", first);

  SECTION("if another process changed it") {
    replace_record(store, "1", raise(first));
    CHECK_THROWS_AS(replace_record(store, "1", recovered(first, "b")),
                    std::runtime_error);
    CHECK(record_in(store) == raise(first));
  }
  SECTION("if the store stays away, when a swap may still come late") {
    store.fail_next(std::vector<Fault>(100, Fault::Late));
    CHECK_THROWS_AS(replace_record(store, "1", recovered(first, "b"), 50ms),
                    StoreAway);
    CHECK(store.deliver_late() == 1);
  }
}
