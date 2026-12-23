// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Gustavo Amigo
//
// ByteCaskDB — DeleteLog: the deletes recent writes made, each with its
// sequence. A `del` is logged by its key, a `del_range` by its bounds.
//
// A plan that carries only the sequence it read at (its read sequence R)
// can see from the key directory alone whether a present key changed since
// R: its entry's sequence is above R. A key absent now leaves no entry, so
// "absent at R too" and "deleted since R" look the same. This log tells
// them apart for every R at or above horizon(); below it the deletes have
// been dropped, and a plan read there is too old to check. A delete counts
// for every key it names, present or not: a `del_range` costs one entry
// whatever it covers.
//
// Every delete is logged under the DB's write lock, so logging one and
// dropping the oldest search nothing: point deletes sit in a ring in sequence
// order, found by a hash of the key, and in sorted blocks for range queries
// (PointRemovals). Range deletes, which are rare, are indexed by a map of
// disjoint key segments each stamped with the latest range delete that
// covered it (RangeSegments), plus a queue in sequence order for dropping the
// oldest and for the rare query against a state older than the newest range
// delete over a key (the `below` bound).
//
// The log trusts only the sequences it was handed. Every write group calls
// record() with its sequence range, deletes or not, and so does the append of
// a change marker. A sequence the log never saw (an ingest, a group resume()
// replayed without its record) may have removed keys it does not hold, so it
// is a gap: a plan read below one is too old. No other path has to tell the
// log anything.
//
// In memory only: the data files are the record. Bounded by max_bytes: past
// it the oldest deletes are dropped and the horizon rises to the newest
// dropped one. With max_bytes 0 nothing is kept: every delete raises the
// horizon.
//
// Thread-safety: record is called under the DB's write lock; the queries run
// there and on writer threads outside it: before the lock, on the head
// (WritePlan::prepare_validation), and, for a plan that appended nothing,
// after it on the published state (DB::settle_unappended). An internal mutex
// serialises them, and each query answers under one hold of it.
// StagedRemovals is not thread-safe: it belongs to one TransientEngineState.

module;
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <iterator>
#include <limits>
#include <map>
#include <mutex>
#include <numeric>
#include <optional>
#include <span>
#include <utility>
#include <vector>

export module bytecask.delete_log;
import bytecask.util;

namespace bytecask {

using LogBytes = std::vector<std::byte>;
using ByteView = std::span<const std::byte>;

// Byte-wise order, the key directory's: std::byte compares unsigned.
export [[nodiscard]] inline auto byte_less(ByteView a, ByteView b) -> bool {
  return std::ranges::lexicographical_compare(a, b);
}

export struct ByteLess {
  using is_transparent = void;
  auto operator()(ByteView a, ByteView b) const -> bool {
    return byte_less(a, b);
  }
};

// key in [from, to).
export [[nodiscard]] inline auto key_in_range(ByteView key, ByteView from,
                                              ByteView to) -> bool {
  return !byte_less(key, from) && byte_less(key, to);
}

// [a_from, a_to) and [b_from, b_to) share a key. Both ranges are non-empty.
export [[nodiscard]] inline auto ranges_overlap(ByteView a_from, ByteView a_to,
                                                ByteView b_from,
                                                ByteView b_to) -> bool {
  return byte_less(a_from, b_to) && byte_less(b_from, a_to);
}

// A del_range's bounds and the sequence that wrote it.
export struct RangeRemoval {
  LogBytes from;
  LogBytes to;
  std::uint64_t seq;
};

// Disjoint key segments, each stamped with the latest range delete that
// covered it. Stamps arrive in ascending sequence, so a new one is the latest
// for everything it covers: stamping [from, to) splits the segments at its
// two bounds and replaces whatever lies between with one segment. Removing a
// stamp, oldest first, removes the segments that still carry it.
export class RangeSegments {
public:
  void stamp(ByteView from, ByteView to, std::uint64_t seq) {
    split_at(from);
    split_at(to);
    // Allocated before anything is erased, so a failure leaves every
    // segment as it was (the splits above change no stamp).
    Map one;
    one.try_emplace(LogBytes{from.begin(), from.end()},
                    Segment{LogBytes{to.begin(), to.end()}, seq});
    const auto first = segs_.lower_bound(from);
    const auto last = segs_.lower_bound(to);
    for (auto it = first; it != last; ++it) bytes_ -= cost(*it);
    segs_.erase(first, last);
    bytes_ += cost(*one.begin());
    segs_.insert(one.extract(one.begin()));
  }

  // The latest stamp covering key; 0 if none does.
  [[nodiscard]] auto latest_at(ByteView key) const -> std::uint64_t {
    auto it = segs_.upper_bound(key);
    if (it == segs_.begin()) return 0;
    --it;
    return byte_less(key, it->second.end) ? it->second.seq : 0;
  }

  // Whether `matches` holds for the stamp of a segment overlapping
  // [from, to).
  template <typename Pred>
  [[nodiscard]] auto any_overlapping(ByteView from, ByteView to,
                                     Pred matches) const -> bool {
    for (auto it = first_overlapping(from); it != segs_.end(); ++it) {
      if (!byte_less(it->first, to)) break;
      if (matches(it->second.seq)) return true;
    }
    return false;
  }

  // Removes the segments of [from, to) still stamped seq. Every older stamp
  // must be gone already: segments it alone covered would stay.
  void unstamp(ByteView from, ByteView to, std::uint64_t seq) noexcept {
    for (Map::const_iterator it = first_overlapping(from); it != segs_.end();) {
      if (!byte_less(it->first, to)) break;
      if (it->second.seq == seq) {
        bytes_ -= cost(*it);
        it = segs_.erase(it);
      } else {
        ++it;
      }
    }
  }

  void clear() noexcept {
    segs_.clear();
    bytes_ = 0;
  }
  [[nodiscard]] auto bytes() const noexcept -> std::size_t { return bytes_; }

private:
  struct Segment {
    LogBytes end;
    std::uint64_t seq;
  };
  using Map = std::map<LogBytes, Segment, ByteLess>;  // by start

  // Rough cost of a segment beyond its bounds' bytes: a map node.
  static constexpr std::size_t kSegmentBytes = 64;
  static auto cost(const Map::value_type &s) noexcept -> std::size_t {
    return s.first.size() + s.second.end.size() + kSegmentBytes;
  }

  // The segment holding `from`, or else the first starting after it.
  [[nodiscard]] auto first_overlapping(ByteView from) const
      -> Map::const_iterator {
    auto it = segs_.upper_bound(from);
    if (it == segs_.begin()) return it;
    const auto prev = std::prev(it);
    return byte_less(from, prev->second.end) ? prev : it;
  }

  // Makes k a segment boundary: the segment strictly containing it becomes
  // two with its stamp. Allocates before it changes anything.
  void split_at(ByteView k) {
    auto it = segs_.upper_bound(k);
    if (it == segs_.begin()) return;
    --it;
    if (!byte_less(it->first, k)) return;      // k starts this segment
    if (!byte_less(k, it->second.end)) return; // k is past it
    Map piece;
    auto &tail = piece.try_emplace(LogBytes{k.begin(), k.end()},
                                   Segment{{}, it->second.seq})
                     .first->second;
    LogBytes head_end{k.begin(), k.end()};
    bytes_ -= cost(*it);
    tail.end = std::move(it->second.end);
    it->second.end = std::move(head_end);
    bytes_ += cost(*it) + cost(*piece.begin());
    segs_.insert(piece.extract(piece.begin()));
  }

  Map segs_;
  std::size_t bytes_{0};
};

// Point deletes in sequence order, oldest first. push() and pop_oldest()
// touch a fixed number of places whatever the size, apart from the doubling
// that amortises to one move per push, and the sort of each block of kBlock
// as it fills.
//
// A delete's id is its position since the first one pushed; its slot is
// id mod the capacity, a power of two.
//  - By key: a hash table of chains, newest first, linked by id. A chain
//    ends at the first id already dropped, so dropping the oldest unlinks
//    nothing, and at the first sequence at or below the one asked about, so a
//    lookup walks only what is newer.
//  - By key range: each full block of kBlock ids carries its order by key.
//    A range query searches the blocks newer than the sequence asked about,
//    and scans the two that are partial (being filled, or being dropped).
export class PointRemovals {
public:
  // seq is above every sequence pushed before. On failure nothing changed.
  void push(LogBytes key, std::uint64_t hash, std::uint64_t seq) {
    if (size() == slots_.size()) grow();
    auto &s = slots_[at(end_)];
    s.key = std::move(key);
    s.hash = hash;
    s.seq = seq;
    link(end_);
    ++end_;
    if (end_ % kBlock == 0 && live(end_ - kBlock)) sort_block(end_ - kBlock);
  }

  // Drops the oldest delete and returns its key. Not empty.
  auto pop_oldest() noexcept -> LogBytes {
    return std::exchange(slots_[at(begin_++)].key, LogBytes{});
  }

  [[nodiscard]] auto empty() const noexcept -> bool { return begin_ == end_; }
  // Deletes there is room for: what the memory held follows, since dropping
  // a delete frees its key and not its slot.
  [[nodiscard]] auto capacity() const noexcept -> std::size_t {
    return slots_.size();
  }
  [[nodiscard]] auto oldest_seq() const noexcept -> std::uint64_t {
    return slots_[at(begin_)].seq;
  }

  // Whether a delete above read_seq and below `below` named key.
  [[nodiscard]] auto removed(ByteView key, std::uint64_t read_seq,
                             std::uint64_t below) const -> bool {
    if (empty()) return false;
    const auto hash = key_hash(key);
    for (auto next = heads_[hash & mask()]; next > begin_;) {
      const auto &s = slots_[at(next - 1)];
      if (s.seq <= read_seq) return false;
      if (s.hash == hash && s.seq < below && std::ranges::equal(s.key, key))
        return true;
      next = s.older;
    }
    return false;
  }

  // Whether such a delete named a key in [from, to).
  [[nodiscard]] auto removed_in(ByteView from, ByteView to,
                                std::uint64_t read_seq,
                                std::uint64_t below) const -> bool {
    for (auto end = end_; end > begin_;) {
      if (slots_[at(end - 1)].seq <= read_seq) return false;
      const auto start = (end - 1) / kBlock * kBlock;
      const auto found = end - start == kBlock && live(start)
                             ? block_has(start, from, to, read_seq, below)
                             : scan_has(std::max(start, begin_), end, from, to,
                                        read_seq, below);
      if (found) return true;
      end = start;
    }
    return false;
  }

  // Calls f(key, hash, seq) for each delete, oldest first, handing over its
  // key, and leaves the list empty. If f throws, the rest is dropped too.
  template <typename F> void drain(F &&f) {
    auto taken = std::exchange(*this, PointRemovals{});
    for (auto id = taken.begin_; id < taken.end_; ++id) {
      auto &s = taken.slots_[taken.at(id)];
      f(s.key, s.hash, s.seq);
    }
  }

  // Frees every delete and the memory that held them.
  void clear() noexcept { *this = PointRemovals{}; }

  // The cost of a delete beyond its key's bytes, for the log's budget: its
  // slot, chain head and place in a block, with room for the capacity being
  // a power of two.
  static constexpr std::size_t kEntryBytes = 96;

private:
  static constexpr std::uint64_t kBlock = 128;

  struct Slot {
    LogBytes key;
    std::uint64_t hash{0};
    std::uint64_t seq{0};
    std::uint64_t older{0};  // the chain's next id + 1; 0 at its end
  };

  [[nodiscard]] auto size() const noexcept -> std::uint64_t {
    return end_ - begin_;
  }
  [[nodiscard]] auto mask() const noexcept -> std::uint64_t {
    return slots_.size() - 1;
  }
  [[nodiscard]] auto at(std::uint64_t id) const noexcept -> std::size_t {
    return static_cast<std::size_t>(id & mask());
  }
  [[nodiscard]] auto live(std::uint64_t id) const noexcept -> bool {
    return id >= begin_;
  }

  void link(std::uint64_t id) noexcept {
    auto &s = slots_[at(id)];
    s.older = std::exchange(heads_[s.hash & mask()], id + 1);
  }

  void sort_block(std::uint64_t start) noexcept {
    const auto first = order_.begin() + static_cast<std::ptrdiff_t>(at(start));
    const auto last = first + static_cast<std::ptrdiff_t>(kBlock);
    std::iota(first, last, std::uint8_t{0});
    // Equal keys keep any order: a query looks at each.
    std::sort(first, last, [&](std::uint8_t a, std::uint8_t b) {
      return byte_less(slots_[at(start + a)].key, slots_[at(start + b)].key);
    });
  }

  [[nodiscard]] static auto matches(const Slot &s, std::uint64_t read_seq,
                                    std::uint64_t below) noexcept -> bool {
    return s.seq > read_seq && s.seq < below;
  }

  // A full block whose ids are all live, by its order.
  [[nodiscard]] auto block_has(std::uint64_t start, ByteView from, ByteView to,
                               std::uint64_t read_seq,
                               std::uint64_t below) const -> bool {
    const auto slot = [&](std::uint8_t i) -> const Slot & {
      return slots_[at(start + i)];
    };
    const auto order = std::span{order_}.subspan(at(start), kBlock);
    auto it = std::ranges::lower_bound(
        order, from, byte_less,
        [&](std::uint8_t i) { return ByteView{slot(i).key}; });
    for (; it != order.end(); ++it) {
      const auto &s = slot(*it);
      if (!byte_less(s.key, to)) return false;
      if (matches(s, read_seq, below)) return true;
    }
    return false;
  }

  [[nodiscard]] auto scan_has(std::uint64_t first, std::uint64_t end,
                              ByteView from, ByteView to,
                              std::uint64_t read_seq,
                              std::uint64_t below) const -> bool {
    for (auto id = first; id < end; ++id) {
      const auto &s = slots_[at(id)];
      if (matches(s, read_seq, below) && key_in_range(s.key, from, to))
        return true;
    }
    return false;
  }

  // Doubles the capacity. Allocates everything before it moves anything.
  void grow() {
    static_assert(kBlock <= std::size_t{1} << 8);  // order_ holds offsets
    PointRemovals next;
    const auto capacity = std::max(kMinCapacity, slots_.size() * 2);
    next.slots_.resize(capacity);
    next.heads_.resize(capacity);
    if (capacity >= kBlock) next.order_.resize(capacity);
    next.begin_ = begin_;
    next.end_ = end_;
    for (auto id = begin_; id < end_; ++id) {
      next.slots_[next.at(id)] = std::move(slots_[at(id)]);
      next.link(id);
    }
    for (auto start = (begin_ + kBlock - 1) / kBlock * kBlock;
         start + kBlock <= end_; start += kBlock) {
      std::copy_n(order_.begin() + static_cast<std::ptrdiff_t>(at(start)),
                  kBlock,
                  next.order_.begin() +
                      static_cast<std::ptrdiff_t>(next.at(start)));
    }
    *this = std::move(next);
  }

  static constexpr std::size_t kMinCapacity = 16;

  std::vector<Slot> slots_;
  std::vector<std::uint64_t> heads_;  // by hash: the newest id + 1; 0 for none
  std::vector<std::uint8_t> order_;   // each full block's offsets, by key
  std::uint64_t begin_{0};            // the oldest id held
  std::uint64_t end_{0};              // the next id
};

export class DeleteLog;

// The deletes one group's slots applied so far, indexed for the checks of
// the group's later slots. Every one is above any read sequence the group
// checks (a read point at or past the head is TooOld, and the group only
// writes above it), so being here is the whole answer. Handed to the
// DeleteLog once the group is appended (DeleteLog::record).
export class StagedRemovals {
public:
  void add_key(ByteView key, std::uint64_t seq) {
    keys_.push(LogBytes{key.begin(), key.end()}, key_hash(key), seq);
    last_seq_ = seq;
  }
  void add_range(ByteView from, ByteView to, std::uint64_t seq) {
    ranges_.push_back({{from.begin(), from.end()}, {to.begin(), to.end()}, seq});
    segments_.stamp(from, to, seq);
    last_seq_ = seq;
  }

  [[nodiscard]] auto empty() const noexcept -> bool { return last_seq_ == 0; }

  // Whether a staged delete names key.
  [[nodiscard]] auto removes(ByteView key) const -> bool {
    if (keys_.removed(key, 0, kNoBound)) return true;
    return segments_.latest_at(key) != 0;
  }

  // Whether a staged delete names a key in [from, to).
  [[nodiscard]] auto removes_any_in(ByteView from, ByteView to) const -> bool {
    if (keys_.removed_in(from, to, 0, kNoBound)) return true;
    return segments_.any_overlapping(from, to,
                                     [](std::uint64_t) { return true; });
  }

private:
  friend class DeleteLog;
  static constexpr auto kNoBound = std::numeric_limits<std::uint64_t>::max();
  PointRemovals keys_;
  std::vector<RangeRemoval> ranges_;  // ascending sequence, for the log
  RangeSegments segments_;            // ranges_, for lookups
  std::uint64_t last_seq_{0};         // 0: nothing staged
};

export class DeleteLog {
public:
  explicit DeleteLog(std::size_t max_bytes) : max_bytes_{max_bytes} {}
  DeleteLog(const DeleteLog &) = delete;
  auto operator=(const DeleteLog &) -> DeleteLog & = delete;

  // A group that assigned sequences [first, last], once it is appended,
  // with its deletes; takes them out of `staged`. A first that does not
  // follow the last sequence recorded means sequences in between came from
  // elsewhere: everything older is forgotten. Storing the deletes may fail
  // for want of memory: the log then forgets everything instead, which makes
  // older plans too old rather than unchecked, since every delete lost is at
  // or below `last`.
  void record(StagedRemovals &staged, std::uint64_t first,
              std::uint64_t last) noexcept {
    std::lock_guard<std::mutex> lk{mu_};
    if (first != recorded_through_ + 1) clear_locked(first - 1);
    recorded_through_ = last;
    if (staged.empty()) return;
    if (max_bytes_ == 0) {
      clear_locked(last);
    } else {
      try {
        record_locked(staged);
      } catch (...) {
        clear_locked(last);
      }
    }
    staged.keys_.clear();
    staged.ranges_.clear();
    staged.segments_.clear();
    staged.last_seq_ = 0;
  }

  // Whether a delete above read_seq and below `below` named key. `below` is
  // the next sequence of the state being checked: deletes a later state made
  // are not part of it. nullopt when read_seq is below the horizon: a delete
  // above it may have been dropped. The horizon is read under the same lock
  // as the deletes, so a record() that drops some cannot fall between them.
  [[nodiscard]] auto removed(ByteView key, std::uint64_t read_seq,
                             std::uint64_t below) const -> std::optional<bool> {
    std::lock_guard<std::mutex> lk{mu_};
    if (!answers_locked(read_seq, below)) return std::nullopt;
    if (keys_.removed(key, read_seq, below)) return true;
    // The key's latest range delete answers alone unless it is at or above
    // `below`; then an earlier one may still fall in the window.
    const auto latest = segments_.latest_at(key);
    if (latest < below) return latest > read_seq;
    return any_range_locked(read_seq, below, [&](const RangeRemoval &r) {
      return key_in_range(key, r.from, r.to);
    });
  }

  // Whether a delete above read_seq and below `below` named a key in
  // [from, to); nullopt below the horizon, as for removed().
  [[nodiscard]] auto removed_in(ByteView from, ByteView to,
                                std::uint64_t read_seq,
                                std::uint64_t below) const
      -> std::optional<bool> {
    std::lock_guard<std::mutex> lk{mu_};
    if (!answers_locked(read_seq, below)) return std::nullopt;
    if (keys_.removed_in(from, to, read_seq, below)) return true;
    auto range_past_below = false;
    const auto in_window = [&](std::uint64_t seq) {
      if (seq >= below) {
        range_past_below = true;
        return false;
      }
      return seq > read_seq;
    };
    // Without a range delete since read_seq no segment can match, and a wide
    // range would walk every one of them to find that out.
    if (ranges_.empty() || ranges_.back().seq <= read_seq) return false;
    if (segments_.any_overlapping(from, to, in_window)) return true;
    if (!range_past_below) return false;
    return any_range_locked(read_seq, below, [&](const RangeRemoval &r) {
      return ranges_overlap(r.from, r.to, from, to);
    });
  }

  [[nodiscard]] auto horizon() const -> std::uint64_t {
    std::lock_guard<std::mutex> lk{mu_};
    return horizon_;
  }
  // The last sequence of the unbroken run record() was handed.
  [[nodiscard]] auto recorded_through() const -> std::uint64_t {
    std::lock_guard<std::mutex> lk{mu_};
    return recorded_through_;
  }
  [[nodiscard]] auto bytes() const -> std::size_t {
    std::lock_guard<std::mutex> lk{mu_};
    return bytes_locked();
  }
  // Point deletes there is room for (PointRemovals::capacity).
  [[nodiscard]] auto point_capacity() const -> std::size_t {
    std::lock_guard<std::mutex> lk{mu_};
    return keys_.capacity();
  }

private:
  // Rough cost of a range delete beyond its bounds, for the max_bytes budget:
  // its queue slot. Its segments are counted by RangeSegments.
  static constexpr std::size_t kRangeBytes = 64;

  [[nodiscard]] auto bytes_locked() const noexcept -> std::size_t {
    return bytes_ + segments_.bytes();
  }

  // Whether every delete above read_seq that a state below `below` holds is
  // here: none was dropped (the horizon), and every sequence up to below - 1
  // came through record() (no gap).
  [[nodiscard]] auto answers_locked(std::uint64_t read_seq,
                                    std::uint64_t below) const noexcept
      -> bool {
    if (read_seq < horizon_) return false;
    return below <= recorded_through_ + 1 || read_seq + 1 >= below;
  }

  // Trims to the budget after each delete, not once at the end: the ring
  // never shrinks, so a group larger than the budget would leave the memory
  // it needed for the whole group allocated.
  void record_locked(StagedRemovals &staged) {
    // Each staged key moves into the log: it is copied once, when staged.
    staged.keys_.drain([&](LogBytes &key, std::uint64_t hash,
                           std::uint64_t seq) {
      const auto size = key.size();
      keys_.push(std::move(key), hash, seq);
      bytes_ += size + PointRemovals::kEntryBytes;
      trim_locked();
    });
    for (auto &r : staged.ranges_) {
      segments_.stamp(r.from, r.to, r.seq);
      bytes_ += r.from.size() + r.to.size() + kRangeBytes;
      ranges_.push_back(std::move(r));
      trim_locked();
    }
  }

  void trim_locked() noexcept {
    while (bytes_locked() > max_bytes_) drop_oldest_locked();
  }

  // Walks the range deletes in (read_seq, below), newest first: only for a
  // state older than the newest range delete over what is asked, so the
  // walk is the range deletes of that window, found by sequence.
  template <typename Pred>
  auto any_range_locked(std::uint64_t read_seq, std::uint64_t below,
                        Pred matches) const -> bool {
    auto it = std::ranges::lower_bound(ranges_, below, {}, &RangeRemoval::seq);
    while (it != ranges_.begin()) {
      --it;
      if (it->seq <= read_seq) return false;
      if (matches(*it)) return true;
    }
    return false;
  }

  // Drops the oldest delete, point or range. Called only while the log
  // holds bytes, so one of the two queues holds something.
  void drop_oldest_locked() noexcept {
    if (ranges_.empty()) {
      drop_oldest_key_locked();
    } else if (keys_.empty()) {
      drop_oldest_range_locked();
    } else if (keys_.oldest_seq() < ranges_.front().seq) {
      drop_oldest_key_locked();
    } else {
      drop_oldest_range_locked();
    }
  }

  void drop_oldest_key_locked() noexcept {
    horizon_ = std::max(horizon_, keys_.oldest_seq());
    bytes_ -= keys_.pop_oldest().size() + PointRemovals::kEntryBytes;
  }

  void drop_oldest_range_locked() noexcept {
    const auto &r = ranges_.front();
    segments_.unstamp(r.from, r.to, r.seq);
    bytes_ -= r.from.size() + r.to.size() + kRangeBytes;
    horizon_ = std::max(horizon_, r.seq);
    ranges_.pop_front();
  }

  void clear_locked(std::uint64_t latest) noexcept {
    keys_.clear();
    ranges_.clear();
    segments_.clear();
    bytes_ = 0;
    horizon_ = std::max(horizon_, latest);
  }

  mutable std::mutex mu_;
  std::size_t max_bytes_;
  std::size_t bytes_{0};
  std::uint64_t horizon_{0};
  // The last sequence of the unbroken run record() was handed; 0 before the
  // first group.
  std::uint64_t recorded_through_{0};
  PointRemovals keys_;
  // Every range delete in sequence order, for dropping the oldest.
  std::deque<RangeRemoval> ranges_;
  // ranges_ as segments, for lookups.
  RangeSegments segments_;
};

} // namespace bytecask
