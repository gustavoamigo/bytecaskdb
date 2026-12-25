// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Gustavo Amigo
//
// tcc_loader.cppm — compiles a plan file in process with TinyCC and links it
// against the plan API by name. The plan sees only the functions in
// plan_api_symbols(): no libc, no other symbol of the process. libtcc.h is
// in this unit's global module fragment, which no importer sees.
//
// prototype: the run-time tier of #493. It loads only the compiler's plans
// (the only plans supported), so no checker runs before it.

module;
#include <algorithm>
#include <chrono>
#include <cstddef>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>

#include "bytecaskdb-sql-layer/algebra/bc_plan.h"

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Weverything"
#include <libtcc.h>
#pragma clang diagnostic pop

export module bytecask.sql.tcc_loader;

import bytecask.sql.ast;
import bytecask.sql.runtime;
import bytecask.sql.stack;

export namespace bytecask::sql {

class TccPlan {
public:
  // Throws std::runtime_error with TinyCC's diagnostics if the file does not
  // compile or link, and 54001 if it nests deeper than TinyCC can follow on
  // this thread's stack.
  [[nodiscard]] static auto compile(std::string_view source) -> std::unique_ptr<TccPlan>;
  // A procedure's file (docs/procedures_design.md), whose entry is proc().
  [[nodiscard]] static auto compile_procedure(std::string_view source) -> std::unique_ptr<TccPlan>;

  ~TccPlan();
  TccPlan(const TccPlan&) = delete;
  TccPlan& operator=(const TccPlan&) = delete;

  // To be called on this thread, now: throws 54001 if the stack it has left
  // does not hold the frames. Valid while this object lives: the code is in
  // memory it owns.
  [[nodiscard]] auto fn() const -> bc_plan_fn {
    check_frames();
    return fn_;
  }
  [[nodiscard]] auto proc_fn() const -> bc_proc_fn {
    check_frames();
    return proc_;
  }
  [[nodiscard]] auto compile_us() const noexcept -> double { return compile_us_; }

private:
  TccPlan() = default;
  TCCState* state_{nullptr};
  bc_plan_fn fn_{nullptr};
  bc_proc_fn proc_{nullptr};
  double compile_us_{0};
  std::size_t frame_bytes_{0};  // the stack a call takes, at most
  void check_frames() const {
    if (frame_bytes_ > stack_left()) throw ast::too_complex();
  }
  [[nodiscard]] static auto build(std::string_view source) -> std::unique_ptr<TccPlan>;
};

}  // namespace bytecask::sql

namespace bytecask::sql {

namespace {

void collect_error(void* opaque, const char* msg) {
  auto& out = *static_cast<std::string*>(opaque);
  out += msg;
  out += '\n';
}

// A void* from tcc_get_symbol as the plan's function type; POSIX guarantees
// the conversion, as for dlsym.
auto as_plan_fn(void* p) -> bc_plan_fn { return reinterpret_cast<bc_plan_fn>(p); }
auto as_proc_fn(void* p) -> bc_proc_fn { return reinterpret_cast<bc_proc_fn>(p); }

// How deep the file's functions call each other: a procedure, its statement,
// the statement's subquery.
constexpr std::size_t kCallDepth = 3;

// What TinyCC's parser takes of the stack for one more level of brackets.
constexpr std::size_t kBracketStack = 2048;

// Its deepest brackets, less those of its // comments, which hold the
// statement's own text.
auto brackets_nested(std::string_view source) -> std::size_t {
  std::size_t depth = 0;
  std::size_t deepest = 0;
  for (std::size_t i = 0; i < source.size(); ++i) {
    char c = source[i];
    if (c == '/' && source.substr(i).starts_with("//")) i = std::min(source.find('\n', i), source.size());
    if (c == '(' || c == '{' || c == '[') deepest = std::max(deepest, ++depth);
    if ((c == ')' || c == '}' || c == ']') && depth > 0) --depth;
  }
  return deepest;
}

}  // namespace

TccPlan::~TccPlan() {
  if (state_ != nullptr) tcc_delete(state_);
}

auto TccPlan::compile(std::string_view source) -> std::unique_ptr<TccPlan> {
  auto start = std::chrono::steady_clock::now();
  auto plan = build(source);
  plan->fn_ = as_plan_fn(tcc_get_symbol(plan->state_, "plan"));
  if (plan->fn_ == nullptr) throw std::runtime_error("plan defines no plan()");
  plan->compile_us_ =
      std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - start).count();
  return plan;
}

auto TccPlan::compile_procedure(std::string_view source) -> std::unique_ptr<TccPlan> {
  auto start = std::chrono::steady_clock::now();
  auto plan = build(source);
  plan->proc_ = as_proc_fn(tcc_get_symbol(plan->state_, "proc"));
  if (plan->proc_ == nullptr) throw std::runtime_error("procedure file defines no proc()");
  plan->compile_us_ =
      std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - start).count();
  return plan;
}

auto TccPlan::build(std::string_view source) -> std::unique_ptr<TccPlan> {
  if (brackets_nested(source) > stack_left() / kBracketStack) throw ast::too_complex();
  std::unique_ptr<TccPlan> plan{new TccPlan};
  std::string errors;
  plan->state_ = tcc_new();
  if (plan->state_ == nullptr) throw std::runtime_error("tcc_new failed");
  auto* s = plan->state_;
  tcc_set_error_func(s, &errors, collect_error);
  // TinyCC's own headers (stdbool.h, stddef.h) and the plan API's header.
  // prototype: both are paths in the build tree, fixed at compile time.
  tcc_set_lib_path(s, SQL_LAYER_TCC_LIB_PATH);
  tcc_add_include_path(s, SQL_LAYER_ALGEBRA_DIR);
  tcc_set_options(s, "-nostdlib");
  tcc_set_output_type(s, TCC_OUTPUT_MEMORY);
  for (const auto& sym : plan_api_symbols()) tcc_add_symbol(s, sym.name, sym.address);
  std::string text{source};
  if (tcc_compile_string(s, text.c_str()) != 0) throw std::runtime_error("plan does not compile:\n" + errors);
  if (tcc_relocate(s) < 0) throw std::runtime_error("plan does not link:\n" + errors);
  unsigned long largest = 0;
  auto all = ::tcc_frame_bytes(s, &largest);
  plan->frame_bytes_ = std::min<std::size_t>(all, kCallDepth * largest);
  return plan;
}

}  // namespace bytecask::sql
