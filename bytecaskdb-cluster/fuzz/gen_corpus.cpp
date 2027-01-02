// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Gustavo Amigo
//
// Writes the seeds of fuzz_cluster_wire: one input for each message shape.
// The inputs are committed; run it again when the messages change.
//
// Run, from the repository root: xmake run gen_cluster_fuzz_corpus

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <string>
#include <variant>

// Imports a module, so after the standard headers.
#include "fuzz_input.h"
#include "wire_samples.h"

using namespace bytecask;
using namespace bytecask::cluster::wire;

namespace {

void write_seed(const std::string& name, std::size_t which, BytesView input) {
  const std::filesystem::path dir{"tests/fuzz/seed/cluster_wire"};
  std::filesystem::create_directories(dir);
  std::ofstream out{dir / name, std::ios::binary};
  out.put(static_cast<char>(which));
  for (const auto b : input) out.put(std::to_integer<char>(b));
}

// The fuzzer adds the checksum itself.
auto unsealed(const Bytes& message) -> BytesView {
  return BytesView{message}.first(message.size() - 4);
}

}  // namespace

int main() {
  int n = 0;
  for (const auto& body : samples::sample_requests())
    write_seed("request_" + std::to_string(n++), fuzz::kAsRequest,
               unsealed(encode(RequestMessage{3, body})));
  n = 0;
  samples::for_each_reply([&]<typename R>(const ReplyMessage<R>& reply) {
    write_seed("reply_" + std::to_string(n++), Request{R{}}.index(),
               unsealed(encode(reply)));
  });
  write_seed("rejection", 0, unsealed(encode(Rejection{})));
  write_seed("plan", fuzz::kAsPlan, encode_plan(samples::sample_plan()));
}
