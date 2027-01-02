// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Gustavo Amigo
//
// Writing the record of a stopped cluster: the operator's two steps, which
// Node::make_record and Node::recover_record are. Internal to the package.

#pragma once

#include <bytecask_cluster.hpp>

#include <chrono>
#include <stdexcept>
#include <string>
#include <vector>

namespace bytecask::cluster {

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
