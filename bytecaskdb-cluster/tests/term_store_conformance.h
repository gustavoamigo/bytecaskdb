// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Gustavo Amigo
//
// What every TermStore has to pass, whoever wrote it. On the public header alone
// and without a test framework, so that an application can check its own store:
// derive a StoreUnderTest and expect check_term_store() to find no failure.

#pragma once

#include <bytecask_cluster.hpp>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace bytecask::cluster {

// One place for a record, which has none yet.
class StoreUnderTest {
public:
  StoreUnderTest() = default;
  StoreUnderTest(const StoreUnderTest&) = delete;
  auto operator=(const StoreUnderTest&) -> StoreUnderTest& = delete;
  virtual ~StoreUnderTest() = default;

  // Another client of that place, as another node has.
  [[nodiscard]] virtual auto client() -> std::shared_ptr<TermStore> = 0;

  // The next three return false if the test cannot do that. What needs it is then
  // skipped, and the report says so.
  //
  // Delete the record, as an operator does.
  [[nodiscard]] virtual auto delete_record() -> bool { return false; }
  // Make the next swap of any client return Unknown, either carried out or never.
  [[nodiscard]] virtual auto lose_next_answer() -> bool { return false; }
  [[nodiscard]] virtual auto lose_next_request() -> bool { return false; }
};

namespace conformance {

using Swapped = TermStore::Swapped;
inline constexpr std::chrono::milliseconds kTimeout{5000};
inline constexpr int kClients = 4;
inline constexpr int kSwapsEach = 25;
inline constexpr int kAttempts = 10;

// Every field is set, with the values that a store may get wrong: numbers that no
// double holds, and ids that need escaping.
inline auto full_record() -> TermRecord {
  constexpr auto most = std::numeric_limits<std::uint64_t>::max();
  TermRecord r;
  r.term = most - 1;
  r.leader = "node-1.example:7000";
  for (std::uint64_t i = 0; i < 40; ++i) {
    r.markers[most - 1 - i] = {most - i, 0x8000'0000'0000'0001 + i};
  }
  r.members = {"node-1.example:7000", "b \"/\\\n\t=,", "\xC3\xA9"};
  r.previous = {"b \"/\\\n\t=,", "node-1.example:7000"};
  r.next_node_number = 32'768;
  r.node_numbers = {{"node-1.example:7000", std::uint16_t{1}},
                    {"b \"/\\\n\t=,", std::uint16_t{32'767}},
                    {"\xC3\xA9", std::uint16_t{300}},
                    {"gone", std::uint16_t{2}}};
  return r;
}

inline auto in_term(std::uint64_t term) -> TermRecord {
  TermRecord r;
  r.term = term;
  r.members = {"a"};
  return r;
}

class Checks {
public:
  explicit Checks(std::unique_ptr<StoreUnderTest> store)
      : store_{std::move(store)}, a_{store_->client()}, b_{store_->client()} {}

  void no_record() {
    const auto none = read(*a_);
    expect(none.version.empty() && none.record == TermRecord{},
           "no record: read gives term 0 and an empty version");
    expect(swap(*a_, "", in_term(1)) == Swapped::Yes,
           "no record: a swap without a version creates it");
    expect(swap(*b_, "", in_term(2)) == Swapped::No,
           "a record: a swap without a version is refused");
    expect(!read(*a_).version.empty(), "a record has a version");
  }

  void keeps_every_field() {
    for (const auto& record : {full_record(), in_term(1)}) {
      put(*a_, record);
      expect(read(*b_).record == record, "a record is read as it was stored");
    }
  }

  void two_swaps_on_one_version() {
    put(*a_, in_term(1));
    const auto at = read(*a_).version;
    expect(swap(*a_, at, in_term(2)) == Swapped::Yes,
           "a swap at the present version is taken");
    expect(swap(*b_, at, in_term(3)) == Swapped::No,
           "a second swap on one version is refused");
    expect(read(*b_).record.term == 2, "a refused swap changes nothing");
  }

  // Each read by the other client, at once.
  void read_after_swap() {
    for (std::uint64_t term = 1; term <= 50; ++term) {
      put(term % 2 == 0 ? *a_ : *b_, in_term(term));
      expect(read(term % 2 == 0 ? *b_ : *a_).record.term == term,
             "a read shows every swap that has returned Yes");
    }
  }

  void versions_do_not_come_back() {
    put(*a_, in_term(1));
    const auto first = read(*a_).version;
    put(*a_, in_term(2));
    put(*a_, in_term(1));
    expect(swap(*a_, first, in_term(3)) == Swapped::No,
           "the version of an earlier record with the same content is refused");
  }

  // As an operator does before make_record, with a swap still on its way.
  void versions_do_not_come_back_after_a_delete() {
    put(*a_, in_term(1));
    const auto first = read(*a_).version;
    if (!store_->delete_record()) {
      skipped.emplace_back("versions after the record was deleted");
      return;
    }
    expect(swap(*a_, first, in_term(2)) == Swapped::No,
           "no record: a swap at the version of a deleted one is refused");
    put(*a_, in_term(1));
    expect(swap(*a_, first, in_term(2)) == Swapped::No,
           "a new record: a swap at the version of a deleted one is refused");
  }

  // Every client counts the term up, and each Yes is one step.
  void contention() {
    put(*a_, in_term(1));
    std::atomic<std::uint64_t> taken{0};
    std::atomic<std::uint64_t> unknown{0};
    std::atomic<std::uint64_t> shown{0};
    std::atomic<bool> went_back{false};
    std::vector<std::thread> threads;
    for (auto i = 0; i < kClients; ++i) {
      threads.emplace_back([&, client = store_->client()] {
        for (auto done = 0, tries = 0; done < kSwapsEach && tries < 10'000;
             ++tries) {
          const auto before = shown.load();
          const auto entry = client->read(kTimeout);
          if (!entry) continue;
          const auto term = entry->record.term;
          if (term < before) went_back = true;
          auto most = shown.load();
          while (most < term && !shown.compare_exchange_weak(most, term)) {
          }
          const auto answer =
              client->swap(entry->version, in_term(term + 1), kTimeout);
          if (answer == Swapped::Unknown) ++unknown;
          if (answer == Swapped::Yes) {
            ++taken;
            ++done;
          }
        }
      });
    }
    for (auto& thread : threads) thread.join();
    expect(!went_back, "a read shows all that an earlier read has shown");
    expect(taken == std::uint64_t{kClients} * kSwapsEach,
           "every client gets its swaps through");
    const auto term = read(*a_).record.term;
    expect(term >= 1 + taken && term <= 1 + taken + unknown,
           "of the swaps on one version one returns Yes");
  }

  // The caller sends the same swap again until it is settled, and then reads.
  void unknown_is_settled_by_the_same_swap() {
    put(*a_, in_term(1));
    auto at = read(*a_).version;
    if (store_->lose_next_answer()) {
      expect(a_->swap(at, in_term(2), kTimeout) == Swapped::Unknown,
             "a swap without an answer returns Unknown");
      expect(answer(*a_, at, in_term(2)) == Swapped::No,
             "a swap that was carried out is refused the second time");
      expect(read(*b_).record.term == 2, "a swap that was carried out is there");
    } else {
      skipped.emplace_back("a swap whose answer is lost");
    }
    at = read(*a_).version;
    if (store_->lose_next_request()) {
      expect(a_->swap(at, in_term(3), kTimeout) == Swapped::Unknown,
             "a swap that did not arrive returns Unknown");
      expect(swap(*a_, at, in_term(3)) == Swapped::Yes,
             "a swap that was not carried out is taken the second time");
      expect(read(*b_).record.term == 3, "the repeated swap is there");
    } else {
      skipped.emplace_back("a swap that does not arrive");
    }
  }

  std::vector<std::string> failures;
  std::vector<std::string> skipped;

private:
  void expect(bool holds, const std::string& what) {
    if (!holds) failures.push_back(what);
  }

  // A store may be without an answer at any time, and not for ever.
  auto read(TermStore& client) -> TermStore::Entry {
    for (auto i = 0; i < kAttempts; ++i) {
      if (auto entry = client.read(kTimeout)) return *std::move(entry);
    }
    expect(false, "a read has an answer within " + std::to_string(kAttempts) +
                      " attempts");
    return {};
  }

  // Sends the swap until it has an answer.
  auto answer(TermStore& client, const std::string& version,
              const TermRecord& next, bool* repeated = nullptr) -> Swapped {
    for (auto i = 0; i < kAttempts; ++i) {
      const auto got = client.swap(version, next, kTimeout);
      if (got != Swapped::Unknown) return got;
      if (repeated != nullptr) *repeated = true;
    }
    expect(false, "a swap has an answer within " + std::to_string(kAttempts) +
                      " attempts");
    return Swapped::Unknown;
  }

  // What the swap has done, also if it was an attempt without an answer.
  auto swap(TermStore& client, const std::string& version, const TermRecord& next)
      -> Swapped {
    bool repeated = false;
    const auto got = answer(client, version, next, &repeated);
    return repeated && got == Swapped::No && read(client).record == next
               ? Swapped::Yes
               : got;
  }

  void put(TermStore& client, const TermRecord& record) {
    expect(swap(client, read(client).version, record) == Swapped::Yes,
           "a swap at the version just read is taken");
  }

  std::unique_ptr<StoreUnderTest> store_;
  std::shared_ptr<TermStore> a_;
  std::shared_ptr<TermStore> b_;
};

}  // namespace conformance

struct TermStoreReport {
  std::vector<std::string> failures;  // the rules that the store breaks
  std::vector<std::string> skipped;   // what was not checked
};

// `fresh` gives a new place at each call.
inline auto check_term_store(
    const std::function<std::unique_ptr<StoreUnderTest>()>& fresh)
    -> TermStoreReport {
  using conformance::Checks;
  TermStoreReport report;
  for (const auto check :
       {&Checks::no_record, &Checks::keeps_every_field,
        &Checks::two_swaps_on_one_version, &Checks::read_after_swap,
        &Checks::versions_do_not_come_back,
        &Checks::versions_do_not_come_back_after_a_delete, &Checks::contention,
        &Checks::unknown_is_settled_by_the_same_swap}) {
    Checks checks{fresh()};
    (checks.*check)();
    report.failures.insert(report.failures.end(), checks.failures.begin(),
                           checks.failures.end());
    report.skipped.insert(report.skipped.end(), checks.skipped.begin(),
                          checks.skipped.end());
  }
  return report;
}

}  // namespace bytecask::cluster
