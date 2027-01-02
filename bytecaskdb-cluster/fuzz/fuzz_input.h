// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Gustavo Amigo
//
// What the first byte of a fuzz_cluster_wire input says: read the rest as the
// reply to the request with this index in wire::Request, or as one of these.

#pragma once

#include <bytecask_cluster.hpp>

#include <cstddef>
#include <variant>

import bytecask.cluster.wire;

namespace bytecask::cluster::wire::fuzz {

inline constexpr std::size_t kAsRequest = std::variant_size_v<Request>;
inline constexpr std::size_t kAsPlan = kAsRequest + 1;
inline constexpr std::size_t kWays = kAsPlan + 1;

}  // namespace bytecask::cluster::wire::fuzz
