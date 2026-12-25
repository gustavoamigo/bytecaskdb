// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Gustavo Amigo
//
// stack.cppm — how much of the calling thread's stack is left, so a walk
// over a statement refuses one nested too deeply (54001) before it runs out
// (docs/planner_design.md, *Statements too deep for the stack*).

module;
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>

#include <pthread.h>

export module bytecask.sql.stack;

export namespace bytecask::sql {

// The bytes of the calling thread's stack a walk may still use: what is
// left of it, less a reserve for the calls below a check that make none of
// their own. 0 when that is gone. Without a limit where the caller runs on a
// stack that is not its thread's (a coroutine's), whose size nothing here can
// know.
[[nodiscard]] auto stack_left() noexcept -> std::size_t;

}  // namespace bytecask::sql

namespace bytecask::sql {

namespace {

constexpr auto kNoLimit = std::numeric_limits<std::size_t>::max();

// The reserve: PostgreSQL's STACK_DEPTH_SLOP, less on a stack too small for it.
constexpr std::size_t kReserve = std::size_t{512} << 10;

// The thread's stack, [low, high): empty where the system does not say.
struct StackBounds {
  std::uintptr_t low{0};
  std::uintptr_t high{0};
};

auto stack_bounds() noexcept -> StackBounds {
  pthread_attr_t attr;
  if (pthread_getattr_np(pthread_self(), &attr) != 0) return {};
  void* low = nullptr;
  std::size_t size = 0;
  auto known = pthread_attr_getstack(&attr, &low, &size) == 0;
  (void)pthread_attr_destroy(&attr);
  if (!known) return {};
  auto at = reinterpret_cast<std::uintptr_t>(low);
  return {at, at + size};
}

}  // namespace

auto stack_left() noexcept -> std::size_t {
  // TLS: process — where this thread's own stack lies, of no DB.
  thread_local const auto bounds = stack_bounds();
  auto here = reinterpret_cast<std::uintptr_t>(__builtin_frame_address(0));
  if (here < bounds.low || here >= bounds.high) return kNoLimit;
  auto left = here - bounds.low;
  auto reserve = std::min<std::size_t>(kReserve, (bounds.high - bounds.low) / 8);
  return left > reserve ? left - reserve : 0;
}

}  // namespace bytecask::sql
