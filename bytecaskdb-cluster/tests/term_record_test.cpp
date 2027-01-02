// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Gustavo Amigo
//
// The changes of the term record, one by one: who may make each, when, and what
// it leaves alone. And how logs rank by it.

#include <bytecask_cluster.hpp>

#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <expected>
#include <limits>
#include <map>
#include <stdexcept>
#include <string>
#include <vector>

import bytecask.cluster.term_record;

using namespace bytecask;
using namespace bytecask::cluster;

namespace {

auto three() -> std::vector<std::string> { return {"a", "b", "c"}; }

auto changed(const NextRecord& next) -> TermRecord {
  REQUIRE(next);
  return *next;
}

// Term 1, led by a, whose marker is registered.
auto led() -> TermRecord {
  return changed(register_marker(first_record("a", three(), {}), 1, "a", {1, 11}));
}

// Every change that only the leader of a term makes.
auto leader_changes(const TermRecord& r, std::uint64_t term,
                    const std::string& self) -> std::vector<NextRecord> {
  return {register_marker(r, term, self, {5, 55}), add_member(r, term, self, "d"),
          remove_member(r, term, self, "c"), prune(r, term, self)};
}

}  // namespace

TEST_CASE("The first record has the term, the leader and a number for each member",
          "[cluster][term_record]") {
  const auto r = first_record("b", three(), {.first_term = 7, .first_node_number = 30});
  CHECK(r.term == 7);
  CHECK(r.leader == "b");
  CHECK(r.markers.empty());
  CHECK(r.members == three());
  CHECK(r.previous.empty());
  CHECK(r.node_numbers ==
        std::map<std::string, std::uint16_t>{{"a", 30}, {"b", 31}, {"c", 32}});
  CHECK(r.next_node_number == 33);

  const auto last = first_record("a", three(), {.first_node_number = 32'765});
  CHECK(last.node_numbers.at("c") == 32'767);
  CHECK(last.next_node_number == 32'768);
}

TEST_CASE("The first record refuses invalid members and starts",
          "[cluster][term_record]") {
  const auto refused = [](std::string leader, std::vector<std::string> members,
                          RecordStart start = {}) {
    CHECK_THROWS_AS(first_record(std::move(leader), std::move(members), start),
                    std::invalid_argument);
  };
  refused("a", {});
  refused("", {});
  refused("d", three());
  refused("", three());
  refused("a", {"a", "b", "a"});
  refused("a", {"a", ""});
  refused("a", three(), {.first_term = 0});
  refused("a", three(), {.first_term = std::numeric_limits<std::uint64_t>::max()});
  refused("a", three(), {.first_node_number = 0});
  refused("a", three(), {.first_node_number = 32'766});

  std::vector<std::string> many;
  for (auto i = 0; i < 32'767; ++i) many.push_back(std::to_string(i));
  CHECK(first_record("0", many, {}).next_node_number == 32'768);
  many.emplace_back("one more");
  refused("0", many);
}

TEST_CASE("Raise takes the next term and the leader away", "[cluster][term_record]") {
  auto expected = led();
  expected.term = 2;
  expected.leader.clear();
  CHECK(raise(led()) == expected);

  auto last = led();
  last.term = std::numeric_limits<std::uint64_t>::max();
  CHECK_THROWS_AS(raise(last), std::overflow_error);
}

TEST_CASE("Name sets the leader of the term that was promised",
          "[cluster][term_record]") {
  const auto r = raise(led());
  auto expected = r;
  expected.leader = "b";
  CHECK(changed(name(r, 2, "b")) == expected);

  CHECK(name(r, 1, "b") == std::unexpected{NoChange::OtherTerm});
  CHECK(name(raise(r), 2, "b") == std::unexpected{NoChange::OtherTerm});
  CHECK(name(r, 2, "d") == std::unexpected{NoChange::NotMember});
  CHECK(name(r, 2, "") == std::unexpected{NoChange::NotMember});
  CHECK(name(expected, 2, "b") == std::unexpected{NoChange::Done});
  CHECK(name(expected, 2, "c") == std::unexpected{NoChange::OtherLeader});
}

TEST_CASE("Register gives a term one marker", "[cluster][term_record]") {
  const auto r = changed(name(raise(led()), 2, "b"));
  auto expected = r;
  expected.markers[2] = {9, 22};
  CHECK(changed(register_marker(r, 2, "b", {9, 22})) == expected);
  CHECK(register_marker(expected, 2, "b", {9, 22}) == std::unexpected{NoChange::Done});
  // A named node that crashed after it registered, and wrote another marker.
  CHECK(register_marker(expected, 2, "b", {9, 23}) ==
        std::unexpected{NoChange::OtherMarker});
}

TEST_CASE("Only the leader of the record's term changes it",
          "[cluster][term_record]") {
  for (const auto& next : leader_changes(led(), 1, "b")) {
    CHECK(next == std::unexpected{NoChange::OtherLeader});
  }
  for (const auto& next : leader_changes(raise(led()), 1, "a")) {
    CHECK(next == std::unexpected{NoChange::OtherTerm});
  }
  for (const auto& next : leader_changes(raise(led()), 2, "")) {
    CHECK(next == std::unexpected{NoChange::OtherLeader});
  }
}

TEST_CASE("A leader without a registered marker changes no member and prunes nothing",
          "[cluster][term_record]") {
  const auto r = changed(name(raise(led()), 2, "a"));
  CHECK(add_member(r, 2, "a", "d") == std::unexpected{NoChange::NotRegistered});
  CHECK(remove_member(r, 2, "a", "b") == std::unexpected{NoChange::NotRegistered});
  CHECK(prune(r, 2, "a") == std::unexpected{NoChange::NotRegistered});
}

TEST_CASE("add_member and remove_member keep every node number",
          "[cluster][term_record]") {
  const auto r = led();

  auto added = r;
  added.members = {"a", "b", "c", "d"};
  added.previous = three();
  added.node_numbers["d"] = 4;
  added.next_node_number = 5;
  CHECK(changed(add_member(r, 1, "a", "d")) == added);
  CHECK(add_member(added, 1, "a", "d") == std::unexpected{NoChange::Done});

  auto removed = added;
  removed.members = {"a", "c", "d"};
  removed.previous = added.members;
  CHECK(changed(remove_member(added, 1, "a", "b")) == removed);
  CHECK(remove_member(removed, 1, "a", "b") == std::unexpected{NoChange::Done});

  // It gets its old number.
  auto back = removed;
  back.members = {"a", "c", "d", "b"};
  back.previous = removed.members;
  CHECK(changed(add_member(removed, 1, "a", "b")) == back);

  CHECK_THROWS_AS(remove_member(r, 1, "a", "a"), std::invalid_argument);
  CHECK_THROWS_AS(add_member(r, 1, "a", ""), std::invalid_argument);
}

TEST_CASE("add_member ends at node number 32,767", "[cluster][term_record]") {
  auto r = led();
  r.next_node_number = 32'767;
  r.node_numbers["gone"] = 9;
  const auto last = changed(add_member(r, 1, "a", "d"));
  CHECK(last.node_numbers.at("d") == 32'767);
  CHECK(add_member(last, 1, "a", "e") == std::unexpected{NoChange::Exhausted});
  CHECK(is_member(changed(add_member(last, 1, "a", "gone")), "gone"));
}

TEST_CASE("Prune keeps the newest 32 markers", "[cluster][term_record]") {
  auto r = led();
  for (std::uint64_t term = 2; term <= 40; ++term) {
    r = changed(name(raise(r), term, "a"));
    if (term % 10 == 0) continue;  // a term whose leader never registered
    r = changed(register_marker(r, term, "a", {term, term * 11}));
    if (r.markers.size() <= 32) {
      CHECK(prune(r, term, "a") == std::unexpected{NoChange::Done});
    }
  }
  r = changed(name(raise(r), 41, "a"));
  CHECK(prune(r, 41, "a") == std::unexpected{NoChange::NotRegistered});
  r = changed(register_marker(r, 41, "a", {41, 451}));

  REQUIRE(r.markers.size() == 37);
  auto expected = r;
  for (std::uint64_t term = 1; term <= 5; ++term) expected.markers.erase(term);
  CHECK(changed(prune(r, 41, "a")) == expected);
  CHECK(expected.markers.size() == 32);
}

TEST_CASE("Logs rank by their newest registered marker, then by sequence",
          "[cluster][term_record]") {
  TermRecord r;
  r.term = 5;
  r.markers = {{1, {1, 11}}, {3, {20, 33}}};
  const auto of = [&](std::uint64_t durable, std::vector<ChangeMarker> markers) {
    return rank(r, durable, markers);
  };
  CHECK(of(50, {{1, 11}}) == Rank{1, 50});
  CHECK(of(20, {{1, 11}, {20, 33}}) == Rank{3, 20});
  CHECK(of(20, {{1, 11}, {20, 33}}) > of(50, {{1, 11}}));
  CHECK(of(21, {{1, 11}, {20, 33}}) > of(20, {{1, 11}, {20, 33}}));

  // An unregistered marker cuts the log, and one below a registered one does not.
  CHECK(of(50, {{1, 11}, {30, 99}}) == Rank{1, 29});
  CHECK(of(50, {{1, 11}, {30, 99}, {40, 98}}) == Rank{1, 29});
  CHECK(of(50, {{1, 11}, {10, 99}, {20, 33}}) == Rank{3, 50});
  // The same place, and another id.
  CHECK(of(50, {{1, 11}, {20, 34}}) == Rank{1, 19});

  // None that is registered: all of these are equal, and below any other.
  CHECK(of(0, {}) == Rank{});
  CHECK(of(50, {}) == Rank{});
  CHECK(of(50, {{7, 77}}) == Rank{});
  CHECK(of(1, {{1, 11}}) > of(50, {}));
}
