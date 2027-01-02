// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Gustavo Amigo
//
// The protocol core in simulation, on real databases (core_simulation.h).

#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <cstdlib>
#include <map>
#include <string>

// Imports modules, so after the standard headers.
#include "core_simulation.h"

using namespace bytecask::cluster::simulation;

namespace {

constexpr Faults kHarsh{.lost = 10, .crash = 1, .store = 10, .engine = 2, .raise = 5};
constexpr Faults kMild{.lost = 2, .crash = 0, .store = 2, .engine = 0, .raise = 2};

auto simulate(std::uint64_t first_seed, int seeds, int nodes, Faults faults)
    -> std::map<std::string, int> {
  std::map<std::string, int> seen;
  for (auto seed = first_seed; seed < first_seed + std::uint64_t(seeds); ++seed) {
    CAPTURE(seed, nodes);
    try {
      World world{seed, nodes, faults};
      world.run(1500);
      world.settle();
      for (const auto& [what, n] : world.seen) seen[what] += n;
    } catch (const Broken& broken) {
      FAIL_CHECK(broken.rule);
    }
  }
  return seen;
}

}  // namespace

TEST_CASE("Cluster core: a cluster without faults elects, replicates and shows all") {
  for (const int nodes : {1, 2, 3, 5}) {
    const auto seen = simulate(1, 3, nodes, {});
    CHECK(seen.at("write") > 0);
    CHECK(seen.at("promotion") == 3);
  }
}

TEST_CASE("Cluster core: what is shown survives lost messages, crashes and elections") {
  std::map<std::string, int> seen;
  for (const int nodes : {3, 5})
    for (const auto& [what, n] : simulate(100, 20, nodes, kHarsh)) seen[what] += n;
  for (const auto& [what, n] : seen) UNSCOPED_INFO(what << " " << n);
  CHECK(seen["crash"] > 100);
  CHECK(seen["raise"] > 100);
  CHECK(seen["promotion"] > 100);
  CHECK(seen["rewind"] > 20);
  CHECK(seen["show"] > 1000);
}

// Seeds from CLUSTER_SEED on, as many as CLUSTER_SEEDS, to look for more.
TEST_CASE("Cluster simulation: more seeds", "[.]") {
  const auto number = [](const char* name, std::uint64_t otherwise) {
    const auto* text = std::getenv(name);
    return text == nullptr ? otherwise : std::stoull(text);
  };
  const auto first = number("CLUSTER_SEED", 1000);
  const auto seeds = static_cast<int>(number("CLUSTER_SEEDS", 100));
  std::map<std::string, int> seen;
  for (const int nodes : {3, 5})
    for (const auto& faults : {kHarsh, kMild})
      for (const auto& [what, n] : simulate(first, seeds, nodes, faults))
        seen[what] += n;
  for (const auto& [what, n] : seen) WARN(what << " " << n);
}
