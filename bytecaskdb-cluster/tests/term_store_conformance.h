// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Gustavo Amigo
//
// What every TermStore has to pass, whoever wrote it. On the public header alone
// and without a test framework, so that an application can check its own store:
// derive a StoreUnderTest and expect term_store_failures() to be empty.

#pragma once

#include <bytecask_cluster.hpp>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <thread>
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

  // Make the next swap of any client return Unknown, either carried out or never.
  // False if the test cannot do that: the checks that need it are then left out.
  [[nodiscard]] virtual auto lose_next_answer() -> bool { return false; }
  [[nodiscard]] virtual auto lose_next_request() -> bool { return false; }
};

namespace conformance {

using Swapped = TermStore::Swapped;
inline constexpr std::chrono::milliseconds kTimeout{5000};
inline constexpr int kClients = 4;
inline constexpr int kSwapsEach = 25;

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
    const auto none = a_->read(kTimeout);
    expect(none && none->version.empty() && none->record == TermRecord{},
           "no record: read gives term 0 and an empty version");
    expect(a_->swap("no such version", in_term(1), kTimeout) == Swapped::No,
           "no record: a swap at a version is refused");
    expect(a_->swap("", in_term(1), kTimeout) == Swapped::Yes,
           "no record: a swap without a version creates it");
    expect(b_->swap("", in_term(2), kTimeout) == Swapped::No,
           "a record: a swap without a version is refused");
    expect(version().has_value() && !version()->empty(),
           "a record has a version");
  }

  void keeps_every_field() {
    for (const auto& record : {full_record(), in_term(1)}) {
      if (!put(record)) return;
      const auto entry = b_->read(kTimeout);
      expect(entry && entry->record == record, "a record is read as it was stored");
    }
  }

  void two_swaps_on_one_version() {
    if (!put(in_term(1))) return;
    const auto at = version().value_or("");
    expect(a_->swap(at, in_term(2), kTimeout) == Swapped::Yes,
           "a swap at the present version is taken");
    expect(b_->swap(at, in_term(3), kTimeout) == Swapped::No,
           "a second swap on one version is refused");
    expect_term(2, "a refused swap changes nothing");
  }

  // Each read by the other client, at once.
  void read_after_swap() {
    for (std::uint64_t term = 1; term <= 50; ++term) {
      const auto& writer = term % 2 == 0 ? a_ : b_;
      const auto& reader = term % 2 == 0 ? b_ : a_;
      if (!put(in_term(term), *writer)) return;
      const auto entry = reader->read(kTimeout);
      expect(entry && entry->record.term == term,
             "a read shows every swap that has returned Yes");
    }
  }

  void versions_do_not_come_back() {
    if (!put(in_term(1))) return;
    const auto first = version().value_or("");
    if (!put(in_term(2)) || !put(in_term(1))) return;
    expect(a_->swap(first, in_term(3), kTimeout) == Swapped::No,
           "the version of an earlier record with the same content is refused");
  }

  // Every client counts the term up, and each Yes is one step.
  void contention() {
    if (!put(in_term(1))) return;
    std::atomic<std::uint64_t> taken{0};
    std::atomic<bool> went_back{false};
    std::vector<std::jthread> threads;
    for (auto i = 0; i < kClients; ++i) {
      threads.emplace_back([&, client = store_->client()] {
        std::uint64_t seen = 0;
        for (auto done = 0, tries = 0; done < kSwapsEach && tries < 10'000;
             ++tries) {
          const auto entry = client->read(kTimeout);
          if (!entry) continue;
          if (entry->record.term < seen) went_back = true;
          seen = entry->record.term;
          const auto next = in_term(seen + 1);
          if (client->swap(entry->version, next, kTimeout) == Swapped::Yes) {
            ++taken;
            ++done;
            seen = next.term;
          }
        }
      });
    }
    threads.clear();
    expect(!went_back, "no read shows less than an earlier one of that client");
    expect(taken == std::uint64_t{kClients} * kSwapsEach,
           "every client gets its swaps through");
    expect_term(1 + taken, "of the swaps on one version one returns Yes");
  }

  // The caller sends the same swap again until it is settled, and then reads.
  void unknown_is_settled_by_the_same_swap() {
    if (!put(in_term(1))) return;
    auto at = version().value_or("");
    if (store_->lose_next_answer()) {
      expect(a_->swap(at, in_term(2), kTimeout) == Swapped::Unknown,
             "a swap without an answer returns Unknown");
      expect(a_->swap(at, in_term(2), kTimeout) == Swapped::No,
             "a swap that was carried out is refused the second time");
      expect_term(2, "a swap that was carried out is there");
    }
    at = version().value_or("");
    if (store_->lose_next_request()) {
      expect(a_->swap(at, in_term(3), kTimeout) == Swapped::Unknown,
             "a swap that did not arrive returns Unknown");
      expect(a_->swap(at, in_term(3), kTimeout) == Swapped::Yes,
             "a swap that was not carried out is taken the second time");
      expect_term(3, "the repeated swap is there");
    }
  }

  std::vector<std::string> failures;

private:
  void expect(bool holds, const std::string& what) {
    if (!holds) failures.push_back(what);
  }

  void expect_term(std::uint64_t term, const std::string& what) {
    const auto entry = b_->read(kTimeout);
    expect(entry && entry->record.term == term, what);
  }

  auto version() -> std::optional<std::string> {
    const auto entry = a_->read(kTimeout);
    return entry ? std::optional{entry->version} : std::nullopt;
  }

  auto put(const TermRecord& record) -> bool { return put(record, *a_); }

  auto put(const TermRecord& record, TermStore& client) -> bool {
    const auto entry = client.read(kTimeout);
    const bool stored = entry && client.swap(entry->version, record, kTimeout) ==
                                     Swapped::Yes;
    expect(stored, "a swap at the version just read is taken");
    return stored;
  }

  std::unique_ptr<StoreUnderTest> store_;
  std::shared_ptr<TermStore> a_;
  std::shared_ptr<TermStore> b_;
};

}  // namespace conformance

// The rules that the store breaks. `fresh` gives a new place at each call.
inline auto term_store_failures(
    const std::function<std::unique_ptr<StoreUnderTest>()>& fresh)
    -> std::vector<std::string> {
  using conformance::Checks;
  std::vector<std::string> failures;
  for (const auto check :
       {&Checks::no_record, &Checks::keeps_every_field,
        &Checks::two_swaps_on_one_version, &Checks::read_after_swap,
        &Checks::versions_do_not_come_back, &Checks::contention,
        &Checks::unknown_is_settled_by_the_same_swap}) {
    Checks checks{fresh()};
    (checks.*check)();
    failures.insert(failures.end(), checks.failures.begin(),
                    checks.failures.end());
  }
  return failures;
}

}  // namespace bytecask::cluster
