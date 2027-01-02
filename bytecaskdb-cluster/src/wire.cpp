// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Gustavo Amigo

#include "wire.h"

#include <crc32c/crc32c.h>

#include <algorithm>
#include <array>
#include <concepts>
#include <limits>
#include <span>
#include <type_traits>
#include <utility>

namespace bytecask::cluster::wire {

namespace {

// Enumerations are written as their values, so the values are part of the
// format. The engine's EntryType is part of its data files already.
static_assert(static_cast<int>(Ack::Caller) == 0);
static_assert(static_cast<int>(Ack::Majority) == 1);
static_assert(static_cast<int>(Outcome::Committed) == 0);
static_assert(static_cast<int>(Outcome::Conflict) == 1);
static_assert(static_cast<int>(Outcome::TooOld) == 2);
static_assert(static_cast<int>(Outcome::NotApplied) == 3);
static_assert(static_cast<int>(Outcome::Unknown) == 4);
static_assert(static_cast<int>(WriteOpKind::Put) == 0);
static_assert(static_cast<int>(WriteOpKind::Del) == 1);
static_assert(static_cast<int>(WriteOpKind::RangeDel) == 2);
static_assert(static_cast<int>(GuardKind::Present) == 0);
static_assert(static_cast<int>(GuardKind::Absent) == 1);
static_assert(static_cast<int>(GuardKind::Unchanged) == 2);

// The byte that starts a Rejection, where other messages have their version.
constexpr std::uint8_t kRejectionVersion = 0;
constexpr std::uint8_t kAnswered = 0;  // the status that is no Refusal
constexpr std::size_t kCrcSize = sizeof(std::uint32_t);

template <typename E>
struct EnumRange;
template <>
struct EnumRange<Ack> {
  static constexpr Ack first = Ack::Caller, last = Ack::Majority;
};
template <>
struct EnumRange<Outcome> {
  static constexpr Outcome first = Outcome::Committed, last = Outcome::Unknown;
};
template <>
struct EnumRange<Refusal> {
  static constexpr Refusal first = Refusal::HigherTerm,
                           last = Refusal::BadTarget;
};
template <>
struct EnumRange<RejectReason> {
  static constexpr RejectReason first = RejectReason::Version,
                                last = RejectReason::Malformed;
};
template <>
struct EnumRange<PullDenied> {
  static constexpr PullDenied first = PullDenied::Forked,
                              last = PullDenied::LimitsTooLow;
};
template <>
struct EnumRange<WriteOpKind> {
  static constexpr WriteOpKind first = WriteOpKind::Put,
                               last = WriteOpKind::RangeDel;
};
template <>
struct EnumRange<GuardKind> {
  static constexpr GuardKind first = GuardKind::Present,
                             last = GuardKind::Unchanged;
};
template <>
struct EnumRange<EntryType> {
  static constexpr EntryType first = EntryType::Put,
                             last = EntryType::ChangeMarker;
};

template <typename E>
auto in_range_of(E e) noexcept -> bool {
  return e >= EnumRange<E>::first && e <= EnumRange<E>::last;
}

// A std::tie of the members to write, in order.
template <typename T>
concept HasFields = requires(T& m) { T::fields(m); };
auto fields_of(auto& m)
  requires HasFields<std::remove_const_t<std::remove_reference_t<decltype(m)>>>
{
  return std::remove_const_t<std::remove_reference_t<decltype(m)>>::fields(m);
}
template <typename M>
  requires std::same_as<std::remove_const_t<M>, ChangeMarker>
auto fields_of(M& m) {
  return std::tie(m.since_sequence, m.id);
}
template <typename P>
  requires std::same_as<std::remove_const_t<P>, Position>
auto fields_of(P& p) {
  return std::tie(p.sequence, p.marker);
}

auto as_chars(BytesView b) -> const char* {
  return reinterpret_cast<const char*>(b.data());
}
auto as_bytes_view(const std::string& s) -> BytesView {
  return std::as_bytes(std::span{s.data(), s.size()});
}

// Appends to `out`.
class Writer {
public:
  explicit Writer(Bytes& out) : out_{out} {}

  template <std::unsigned_integral T>
    requires(!std::same_as<T, bool>)
  void put(T v) {
    std::array<std::byte, sizeof(T)> le{};
    for (std::size_t i = 0; i < sizeof(T); ++i)
      le[i] = static_cast<std::byte>((v >> (8U * i)) & 0xFFU);
    raw(le);
  }
  void put(bool v) { put(static_cast<std::uint8_t>(v ? 1 : 0)); }
  template <typename E>
    requires std::is_enum_v<E>
  void put(E e) {
    if (!in_range_of(e))
      throw std::invalid_argument{"cluster message: no such enumerator"};
    put(static_cast<std::uint8_t>(e));
  }
  void put(BytesView b) {
    count(b.size());
    raw(b);
  }
  void put(const Bytes& b) { put(BytesView{b}); }
  void put(const std::string& s) { put(as_bytes_view(s)); }
  void put(const std::vector<ChangeMarker>& list) {
    count(list.size());
    for (const auto& m : list) put(m);
  }
  template <typename T>
  void put(const std::optional<T>& v) {
    put(v.has_value());
    if (v) put(*v);
  }
  template <typename... Ts>
  void put(const std::variant<Ts...>& v) {
    static_assert(sizeof...(Ts) <= std::numeric_limits<std::uint8_t>::max());
    put(static_cast<std::uint8_t>(v.index()));
    std::visit([&](const auto& alternative) { put(alternative); }, v);
  }
  void put(const Slice& s) {
    put(s.header.from_sequence);
    put(s.header.marker);
    put(s.encoded());
  }
  template <typename T>
    requires requires(const T& m) { fields_of(m); }
  void put(const T& m) {
    if constexpr (requires { m.valid(); }) {
      if (!m.valid())
        throw std::invalid_argument{"cluster message: fields disagree"};
    }
    std::apply([&](const auto&... field) { (put(field), ...); },
               fields_of(m));
  }

  // The number of elements that follow, or of bytes.
  void count(std::size_t n) {
    if (!std::in_range<std::uint32_t>(n))
      throw std::invalid_argument{"cluster message: over 4 GiB"};
    put(static_cast<std::uint32_t>(n));
  }

  void seal() {
    put(crc32c::Crc32c(as_chars(out_), out_.size()));
  }

private:
  void raw(BytesView b) { out_.insert(out_.end(), b.begin(), b.end()); }
  Bytes& out_;
};

class Reader {
public:
  explicit Reader(BytesView in) : in_{in} {}

  template <typename T>
    requires(std::unsigned_integral<T> && !std::same_as<T, bool>)
  auto get() -> T {
    const auto b = raw(sizeof(T));
    T v{0};
    for (std::size_t i = 0; i < sizeof(T); ++i)
      v = static_cast<T>(v | static_cast<T>(std::to_integer<T>(b[i])
                                            << (8U * i)));
    return v;
  }
  template <typename E>
    requires std::is_enum_v<E>
  auto get() -> E {
    const auto e = static_cast<E>(get<std::uint8_t>());
    if (!in_range_of(e)) throw WireError{"cluster message: unknown value"};
    return e;
  }
  // Borrows from the input.
  auto bytes() -> BytesView { return raw(get<std::uint32_t>()); }

  template <typename T>
    requires(std::unsigned_integral<T> || std::is_enum_v<T>)
  void read(T& v) {
    v = get<T>();
  }
  void read(bool& v) {
    const auto b = get<std::uint8_t>();
    if (b > 1) throw WireError{"cluster message: a bool above 1"};
    v = b == 1;
  }
  void read(Bytes& v) {
    const auto b = bytes();
    v.assign(b.begin(), b.end());
  }
  void read(std::string& v) {
    const auto b = bytes();
    v.assign(as_chars(b), b.size());
  }
  // Grows with what is there: the count alone allocates nothing.
  void read(std::vector<ChangeMarker>& list) {
    for (auto n = get<std::uint32_t>(); n > 0; --n) read(list.emplace_back());
  }
  template <typename T>
  void read(std::optional<T>& v) {
    bool there{false};
    read(there);
    if (there) read(v.emplace());
  }
  template <typename... Ts>
  void read(std::variant<Ts...>& v) {
    const auto index = get<std::uint8_t>();
    if (index >= sizeof...(Ts)) throw WireError{"cluster message: unknown case"};
    [&]<std::size_t... I>(std::index_sequence<I...>) {
      ((index == I ? read(v.template emplace<I>()) : void()), ...);
    }(std::index_sequence_for<Ts...>{});
  }
  void read(Slice& s) {
    ChangeHeader header;
    read(header.from_sequence);
    read(header.marker);
    Bytes encoded;
    read(encoded);
    s = Slice{header, std::move(encoded)};
  }
  template <typename T>
    requires requires(T& m) { fields_of(m); }
  void read(T& m) {
    std::apply([&](auto&... field) { (read(field), ...); }, fields_of(m));
    if constexpr (requires { m.valid(); }) {
      if (!m.valid()) throw WireError{"cluster message: fields disagree"};
    }
  }

  [[nodiscard]] auto at_end() const noexcept -> bool { return in_.empty(); }
  void expect_end() const {
    if (!at_end()) throw WireError{"cluster message: bytes left over"};
  }

private:
  auto raw(std::size_t n) -> BytesView {
    if (n > in_.size()) throw WireError{"cluster message: cut short"};
    const auto b = in_.first(n);
    in_ = in_.subspan(n);
    return b;
  }
  BytesView in_;
};

// Checks the checksum, and returns what it covers.
auto unsealed(BytesView bytes) -> BytesView {
  if (bytes.size() <= kCrcSize) throw WireError{"cluster message: cut short"};
  const auto covered = bytes.first(bytes.size() - kCrcSize);
  if (Reader{bytes.last(kCrcSize)}.get<std::uint32_t>() !=
      crc32c::Crc32c(as_chars(covered), covered.size()))
    throw WireError{"cluster message: wrong checksum"};
  return covered;
}

void check_version(std::uint8_t version) {
  if (version < kOldestVersion || version > kNewestVersion)
    throw WireError{"cluster message: version " + std::to_string(version),
                    RejectReason::Version};
}

// Reads the body of the request type whose kKind is `kind`.
template <typename... Rs>
auto read_body(Kind kind, Reader& r, std::type_identity<std::variant<Rs...>>)
    -> std::variant<Rs...> {
  std::optional<std::variant<Rs...>> body;
  const auto try_as = [&]<typename R>(std::type_identity<R>) {
    if (kind == R::kKind) r.read(std::get<R>(body.emplace(R{})));
  };
  (try_as(std::type_identity<Rs>{}), ...);
  if (!body) throw WireError{"cluster message: unknown kind"};
  return std::move(*body);
}

auto read_entry(Reader& r) -> DataEntryView {
  const auto sequence = r.get<std::uint64_t>();
  const auto type = r.get<EntryType>();
  const auto key = r.bytes();
  const auto value = r.bytes();
  return {sequence, type, key, value};
}

}  // namespace

WireError::WireError(const std::string& what, RejectReason reason)
    : std::runtime_error{what}, reason_{reason} {}
WireError::~WireError() = default;

auto valid_history(std::uint64_t durable_sequence,
                   const std::vector<ChangeMarker>& markers) noexcept -> bool {
  std::optional<std::uint64_t> last;
  for (const auto& m : markers) {
    if (m.since_sequence > durable_sequence) return false;
    if (last && m.since_sequence <= *last) return false;
    last = m.since_sequence;
  }
  return true;
}

auto PlanOutcome::valid() const noexcept -> bool {
  switch (outcome) {
    case Outcome::Committed:
    case Outcome::Conflict:
    case Outcome::TooOld:
      return at.has_value();
    case Outcome::NotApplied:
      return !at.has_value();
    case Outcome::Unknown:
      return true;
  }
  return false;
}

// ---------------------------------------------------------------------------
// Plans
// ---------------------------------------------------------------------------

auto encoded_size(const WritePlan& plan) -> std::size_t {
  constexpr std::size_t kKind = 1, kCount = sizeof(std::uint32_t);
  constexpr std::size_t kBase = 3 * sizeof(std::uint64_t);
  std::size_t n = 1 + (plan.read_sequence() ? kBase : 0) + 3 * kCount;
  for (const auto& op : plan.writes()) {
    n += kKind + kCount + op.key.size();
    if (op.kind != WriteOpKind::Del) n += kCount + op.value.size();
  }
  for (const auto& guard : plan.guards())
    n += kKind + kCount + guard.key.size();
  for (const auto& range : plan.range_guards())
    n += 2 * kCount + range.from.size() + range.to.size();
  return n;
}

auto encode_plan(const WritePlan& plan) -> Bytes {
  Bytes out;
  out.reserve(encoded_size(plan));
  Writer w{out};
  const auto sequence = plan.read_sequence();
  w.put(sequence.has_value());
  if (sequence) {
    w.put(*sequence);
    w.put(plan.read_marker().value());
  }
  const auto writes = plan.writes();
  w.count(writes.size());
  for (const auto& op : writes) {
    w.put(op.kind);
    w.put(op.key);
    if (op.kind != WriteOpKind::Del) w.put(op.value);
  }
  const auto guards = plan.guards();
  w.count(guards.size());
  for (const auto& guard : guards) {
    w.put(guard.kind);
    w.put(guard.key);
  }
  const auto ranges = plan.range_guards();
  w.count(ranges.size());
  for (const auto& range : ranges) {
    w.put(range.from);
    w.put(range.to);
  }
  return out;
}

auto decode_plan(BytesView encoded, SizeLimits limits) -> WritePlan {
  Reader r{encoded};
  bool has_base{false};
  r.read(has_base);
  auto plan = [&] {
    if (!has_base) return WritePlan{limits};
    const auto sequence = r.get<std::uint64_t>();
    ChangeMarker marker;
    r.read(marker);
    return WritePlan{sequence, marker, limits};
  }();

  for (auto n = r.get<std::uint32_t>(); n > 0; --n) {
    const auto kind = r.get<WriteOpKind>();
    const auto key = r.bytes();
    switch (kind) {
      case WriteOpKind::Put:
        plan.put(key, r.bytes());
        break;
      case WriteOpKind::Del:
        plan.del(key);
        break;
      case WriteOpKind::RangeDel:
        plan.del_range(key, r.bytes());
        break;
    }
  }

  std::optional<BytesView> last;
  for (auto n = r.get<std::uint32_t>(); n > 0; --n) {
    const auto kind = r.get<GuardKind>();
    const auto key = r.bytes();
    if (last && !std::ranges::lexicographical_compare(*last, key))
      throw WireError{"cluster plan: guards out of order"};
    last = key;
    switch (kind) {
      case GuardKind::Present:
        plan.ensure_present(key);
        break;
      case GuardKind::Absent:
        plan.ensure_absent(key);
        break;
      case GuardKind::Unchanged:
        if (!has_base) throw WireError{"cluster plan: a guard needs a base"};
        plan.ensure_unchanged(key);
        break;
    }
  }

  for (auto n = r.get<std::uint32_t>(); n > 0; --n) {
    if (!has_base) throw WireError{"cluster plan: a range guard needs a base"};
    const auto from = r.bytes();
    plan.ensure_range_unchanged(from, r.bytes());
  }
  r.expect_end();
  return plan;
}

// ---------------------------------------------------------------------------
// Slices
// ---------------------------------------------------------------------------

Slice::Slice(ChangeHeader h, Bytes encoded)
    : header{h}, encoded_{std::move(encoded)} {
  for (Reader r{encoded_}; !r.at_end();) (void)read_entry(r);
}

void Slice::add(const DataEntryView& entry) {
  const auto whole = encoded_.size();
  try {
    Writer w{encoded_};
    w.put(entry.sequence);
    w.put(entry.entry_type);
    w.put(entry.key);
    w.put(entry.value);
  } catch (...) {
    encoded_.resize(whole);
    throw;
  }
}

auto Slice::entries() const -> std::vector<DataEntryView> {
  std::vector<DataEntryView> out;
  for (Reader r{encoded_}; !r.at_end();) out.push_back(read_entry(r));
  return out;
}

// ---------------------------------------------------------------------------
// Envelopes
// ---------------------------------------------------------------------------

auto encode(const RequestMessage& message) -> Bytes {
  Bytes out;
  Writer w{out};
  w.put(kNewestVersion);
  std::visit(
      [&]<typename R>(const R& body) {
        w.put(static_cast<std::uint8_t>(R::kKind));
        w.put(message.term);
        w.put(body);
      },
      message.body);
  w.seal();
  return out;
}

auto decode_request(BytesView bytes) -> RequestMessage {
  Reader r{unsealed(bytes)};
  check_version(r.get<std::uint8_t>());
  const auto kind = static_cast<Kind>(r.get<std::uint8_t>());
  const auto term = r.get<std::uint64_t>();
  RequestMessage message{term, read_body(kind, r, std::type_identity<Request>{})};
  r.expect_end();
  return message;
}

template <typename R>
auto encode(const ReplyMessage<R>& message) -> Bytes {
  Bytes out;
  Writer w{out};
  w.put(kNewestVersion);
  w.put(static_cast<std::uint8_t>(R::kKind));
  w.put(message.term);
  if (const auto* refusal = std::get_if<Refusal>(&message.body)) {
    w.put(*refusal);
  } else {
    w.put(kAnswered);
    w.put(std::get<typename R::Reply>(message.body));
  }
  w.seal();
  return out;
}

auto encode(const Rejection& rejection) -> Bytes {
  Bytes out;
  Writer w{out};
  w.put(kRejectionVersion);
  w.put(rejection.reason);
  w.put(rejection.oldest);
  w.put(rejection.newest);
  w.seal();
  return out;
}

template <typename R>
auto decode_reply(BytesView bytes)
    -> std::variant<ReplyMessage<R>, Rejection> {
  Reader r{unsealed(bytes)};
  const auto version = r.get<std::uint8_t>();
  if (version == kRejectionVersion) {
    Rejection rejection;
    r.read(rejection.reason);
    r.read(rejection.oldest);
    r.read(rejection.newest);
    r.expect_end();
    return rejection;
  }
  check_version(version);
  if (static_cast<Kind>(r.get<std::uint8_t>()) != R::kKind)
    throw WireError{"cluster message: the reply to another kind of request"};
  ReplyMessage<R> message;
  r.read(message.term);
  const auto status = r.get<std::uint8_t>();
  if (status == kAnswered) {
    r.read(message.body.template emplace<typename R::Reply>());
  } else {
    const auto refusal = static_cast<Refusal>(status);
    if (!in_range_of(refusal)) throw WireError{"cluster message: unknown status"};
    message.body = refusal;
  }
  r.expect_end();
  return message;
}

BYTECASK_CLUSTER_REPLIES()

}  // namespace bytecask::cluster::wire
