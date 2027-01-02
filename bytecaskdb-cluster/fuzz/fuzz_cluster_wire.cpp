// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Gustavo Amigo
//
// libFuzzer harness for the messages between nodes (src/wire.cppm). What is read
// has to be the same message when it is written and read again.
//
// Input: one byte that says how to read the rest (fuzz_input.h), and then a
// message without its checksum, which is added here, or a plan.
//
// Run: scripts/run_fuzz.sh fuzz_cluster_wire 300

#include <crc32c/crc32c.h>

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <span>
#include <stdexcept>
#include <type_traits>
#include <variant>

// Imports a module, so after the standard headers.
#include "fuzz_input.h"

using namespace bytecask;
using namespace bytecask::cluster::wire;

namespace {

void require(bool ok) {
  if (!ok) std::abort();
}

template <typename R>
void read_reply(const Bytes& message) {
  const auto reply = decode_reply<R>(message);
  require(decode_reply<R>(std::visit([](const auto& m) { return encode(m); },
                                     reply)) == reply);
}

template <typename... Rs>
void read_as(std::size_t which, const Bytes& message,
             std::type_identity<std::variant<Rs...>>) {
  std::size_t i = 0;
  ((which == i++ ? read_reply<Rs>(message) : void()), ...);
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data,
                                      std::size_t size) {
  if (size == 0) return 0;
  const std::size_t which = data[0] % fuzz::kWays;
  const auto in = std::as_bytes(std::span{data + 1, size - 1});
  Bytes message{in.begin(), in.end()};
  if (which == fuzz::kAsPlan) {
    try {
      // Its bytes may differ from ours, but not from those of the same plan.
      const auto plan = encode_plan(decode_plan(message, {}));
      require(encode_plan(decode_plan(plan, {})) == plan);
    } catch (const WireError&) {
    } catch (const std::invalid_argument&) {
      // Over the limits, or an empty range.
    }
    return 0;
  }
  const auto crc = crc32c::Crc32c(
      reinterpret_cast<const char*>(message.data()), message.size());
  message.push_back(std::byte{0x7d});
  for (unsigned i = 0; i < 4; ++i)
    message.push_back(static_cast<std::byte>((crc >> (8U * i)) & 0xFFU));
  try {
    if (which == fuzz::kAsRequest) {
      const auto request = decode_request(message);
      require(decode_request(encode(request)) == request);
    } else {
      read_as(which, message, std::type_identity<Request>{});
    }
  } catch (const WireError&) {
  }
  return 0;
}
