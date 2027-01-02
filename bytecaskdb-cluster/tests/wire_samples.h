// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Gustavo Amigo
//
// One message of each shape, for wire_test.cpp and the fuzzer's seeds.

#pragma once

#include <bytecask_cluster.hpp>

#include <optional>
#include <span>
#include <string_view>
#include <vector>

import bytecask.cluster.wire;

namespace bytecask::cluster::wire::samples {

inline auto view(std::string_view s) -> BytesView {
  return std::as_bytes(std::span{s.data(), s.size()});
}

inline constexpr ChangeMarker kMarker{7, 0x0102030405060708};
inline constexpr Position kAt{9, kMarker};

inline auto sample_plan() -> WritePlan {
  WritePlan plan{5, kMarker};
  plan.put(view("a"), view("1"));
  plan.del(view("b"));
  plan.del_range(view("c"), view("d"));
  plan.put(view(""), view(""));
  plan.ensure_unchanged(view("z"));
  plan.ensure_present(view("b"));
  plan.ensure_absent(view(""));
  plan.ensure_range_unchanged(view("m"), view("n"));
  return plan;
}

inline auto sample_slice() -> Slice {
  Slice slice{ChangeHeader{kMarker, 9}};
  slice.add({10, EntryType::Put, view("k"), view("v")});
  slice.add({11, EntryType::RangeDel, view("a"), view("b")});
  return slice;
}

// One of each, with the term 3.
inline auto sample_requests() -> std::vector<Request> {
  return {PromiseRequest{},
          ConfirmRequest{0xAB},
          PullRequest{kAt, 1, 2, 3, 4, 5, 6, 7},
          RewindInfoRequest{9, {{1, 2}, kMarker}},
          OpenRequest{0xCD, std::nullopt},
          OpenRequest{0xCD, 0xEF},
          CommitRequest{1, 2, Ack::Majority, encode_plan(sample_plan())},
          CommitRequest{1, 2, Ack::Caller, {}},
          SettleRequest{1, 2},
          CatchUpRequest{1},
          DrainRequest{"n2"}};
}

// Calls f with one reply of each shape, and with a refusal.
template <typename F>
void for_each_reply(F&& f) {
  f(ReplyMessage<PromiseRequest>{3, PromiseReply{true, 9, {{1, 2}, kMarker}}});
  f(ReplyMessage<ConfirmRequest>{3, ConfirmReply{0xAB}});
  f(ReplyMessage<PullRequest>{
      3, PullReply{PullAccepted{1, 2, 3, 4, sample_slice()}}});
  f(ReplyMessage<PullRequest>{3, PullReply{PullDenied::CopyNeeded}});
  f(ReplyMessage<RewindInfoRequest>{3, RewindInfoReply{kAt, true}});
  f(ReplyMessage<OpenRequest>{3, OpenReply{Opened{}}});
  f(ReplyMessage<OpenRequest>{3, OpenReply{OtherSession{0xEF}}});
  f(ReplyMessage<CommitRequest>{3, PlanOutcome{Outcome::Committed, kAt}});
  f(ReplyMessage<SettleRequest>{3,
                                PlanOutcome{Outcome::NotApplied, std::nullopt}});
  f(ReplyMessage<SettleRequest>{3, PlanOutcome{Outcome::Unknown, kAt}});
  f(ReplyMessage<CatchUpRequest>{3, CatchUpReply{kAt}});
  f(ReplyMessage<DrainRequest>{3, DrainReply{2500}});
  f(ReplyMessage<CommitRequest>{4, Refusal::HigherTerm});
  f(ReplyMessage<SettleRequest>{3, Refusal::NoSession});
  f(ReplyMessage<DrainRequest>{3, Refusal::BadTarget});
}

}  // namespace bytecask::cluster::wire::samples
