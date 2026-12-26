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
#include <optional>
#include <utility>

#include <pthread.h>

export module bytecask.sql.stack;

export namespace bytecask::sql {

// The bytes of the calling thread's stack a walk may still use: what is
// left of it, less a reserve for the calls below a check that make none of
// their own. 0 when that is gone, or on a stack no larger than the reserve.
// Without a limit where the caller runs on a stack that is not its thread's
// (a coroutine's), whose size nothing here can know.
[[nodiscard]] auto stack_left() noexcept -> std::size_t;

// What TinyCC's parser takes of the stack for one more level of brackets in
// a generated plan.
inline constexpr std::size_t kBracketStack = 2048;

// The stack taken by the calls made while one of these lives, as far down as
// they asked stack_left(). On its thread only.
class StackUse {
public:
  StackUse() noexcept;
  ~StackUse();
  StackUse(const StackUse&) = delete;
  StackUse& operator=(const StackUse&) = delete;
  StackUse(StackUse&&) = delete;
  StackUse& operator=(StackUse&&) = delete;
  [[nodiscard]] auto bytes() const noexcept -> std::size_t;

private:
  std::uintptr_t from_;
  std::uintptr_t outer_;  // how deep the calls before it went
};

// Runs f(arg) on a thread of its own with `bytes` of stack left, and waits
// for it. False, and f not run, where there is no such thread to be had.
[[nodiscard]] auto run_with_stack(std::size_t bytes, void (*f)(void*), void* arg) noexcept -> bool;

}  // namespace bytecask::sql

namespace bytecask::sql {

namespace {

constexpr auto kNoLimit = std::numeric_limits<std::size_t>::max();

// The reserve: PostgreSQL's STACK_DEPTH_SLOP, less on a stack too small for
// it, but never less than the calls below a check take. The longest such
// chain of a debug build is some 42 KB, 28 of them the frame of the parser's
// predicate().
constexpr std::size_t kReserve = std::size_t{512} << 10;
constexpr std::size_t kLeastReserve = std::size_t{64} << 10;

// What a thread is taken to have below the first call that asked, for as long
// as the system does not say.
constexpr std::size_t kAssumed = std::size_t{1} << 20;

// The thread's stack, [low, high).
struct StackBounds {
  std::uintptr_t low{0};
  std::uintptr_t high{0};
};

// The bounds the system gives, or nullopt: for the main thread it reads
// /proc/self/maps, so it has none to give while the process is out of file
// descriptors.
auto stack_bounds() noexcept -> std::optional<StackBounds> {
  pthread_attr_t attr;
  if (pthread_getattr_np(pthread_self(), &attr) != 0) return std::nullopt;
  void* low = nullptr;
  std::size_t size = 0;
  auto known = pthread_attr_getstack(&attr, &low, &size) == 0;
  (void)pthread_attr_destroy(&attr);
  if (!known) return std::nullopt;
  auto at = reinterpret_cast<std::uintptr_t>(low);
  return StackBounds{at, at + size};
}

// TLS: scratch — the lowest frame that asked, for StackUse.
thread_local std::uintptr_t lowest = std::numeric_limits<std::uintptr_t>::max();

auto frame() noexcept -> std::uintptr_t { return reinterpret_cast<std::uintptr_t>(__builtin_frame_address(0)); }

}  // namespace

auto stack_left() noexcept -> std::size_t {
  // TLS: process — where this thread's own stack lies, of no DB.
  thread_local StackBounds bounds;
  // TLS: process — whether the system said so, or it is kAssumed.
  thread_local bool known = false;
  const auto here = frame();
  if (!known) {  // a failure does not last: asked again until it is answered
    if (auto given = stack_bounds()) {
      bounds = *given;
      known = true;
    } else if (bounds.high == 0) {
      bounds = {here - std::min<std::uintptr_t>(here, kAssumed), std::numeric_limits<std::uintptr_t>::max()};
    }
  }
  if (here < bounds.low || here >= bounds.high) return kNoLimit;
  lowest = std::min(lowest, here);
  auto left = here - bounds.low;
  auto reserve = std::clamp<std::size_t>((bounds.high - bounds.low) / 8, kLeastReserve, kReserve);
  return left > reserve ? left - reserve : 0;
}

StackUse::StackUse() noexcept : from_{frame()}, outer_{std::exchange(lowest, from_)} {}

StackUse::~StackUse() { lowest = std::min(lowest, outer_); }

auto StackUse::bytes() const noexcept -> std::size_t { return from_ - std::min(lowest, from_); }

auto run_with_stack(std::size_t bytes, void (*f)(void*), void* arg) noexcept -> bool {
  struct Call {
    void (*f)(void*);
    void* arg;
  } call{f, arg};
  auto* run = +[](void* p) -> void* {
    const auto& c = *static_cast<const Call*>(p);
    c.f(c.arg);
    return nullptr;
  };
  constexpr std::size_t kPage = std::size_t{64} << 10;  // the largest a system has
  const auto size = (bytes / kPage + 1) * kPage + kReserve;
  pthread_attr_t attr;
  if (pthread_attr_init(&attr) != 0) return false;
  pthread_t thread{};
  auto started = pthread_attr_setstacksize(&attr, size) == 0 && pthread_create(&thread, &attr, run, &call) == 0;
  (void)pthread_attr_destroy(&attr);
  return started && pthread_join(thread, nullptr) == 0;
}

}  // namespace bytecask::sql
