// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Gustavo Amigo
//
// ByteCaskDB — persistent B+ tree with blind leaves.
//
// Inner nodes, path copying, bulk building and node memory are the B+ tree
// core's (btree_core.cppm). A leaf stores no key bytes: each entry is a crit bit
// (the first bit where the key differs from the previous key in the leaf), a
// 24-bit fingerprint and the location of the record that holds the key: 12
// bytes. A point lookup scans the leaf's fingerprints and reads the key of
// each match through a caller-supplied resolver until one is the query. An
// insert or lower_bound needs a position, so it walks the crit bits to one
// candidate and reads that key to place the query exactly. See
// docs/blind_leaf_btree_design.md.

module;
#include <algorithm>
#include <array>
#include <bit>
#include <cassert>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <limits>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>
#if defined(__x86_64__) || defined(__i386__)
#include <immintrin.h>
#elif defined(__ARM_NEON) && defined(__aarch64__)
#include <arm_neon.h>
#endif

export module bytecask.blind_btree;
import bytecask.btree_core;
import bytecask.version_chain;

namespace bytecask {

// Where the record holding a key lives. While any version can hold it, a
// (file_id, offset) pair names one record — an id is reused only once nothing
// holds its file (bytecask.file_id) — so equal locations mean the same
// record. Sizes are the record's own business: its header has them.
export struct BlindRef {
  std::uint32_t file_id{0};
  std::uint32_t offset{0};
  friend auto operator==(const BlindRef &, const BlindRef &) -> bool = default;
};

export inline constexpr std::uint32_t kBlindMaxFileId = (1u << 20) - 1;

// The leaf size the engine uses, in bytes: a jemalloc size class, 80 entries.
// Chosen over 1,280 (101 entries) by measurement; see "Leaf size, revisited"
// in docs/blind_leaf_btree_design.md.
export inline constexpr std::size_t kBlindLeafBytes = 1024;
static_assert(kBlindLeafBytes == kBTreeNodeBytes,
              "NodePool would not recycle the blind tree's leaves");

// Reads the key of the record at a location. The returned span is valid until
// the next call on the same resolver; the tree never holds two at once.
export template <typename R>
concept BlindKeyResolver = requires(R &r, BlindRef ref) {
  { r.key_at(ref) } -> std::convertible_to<std::span<const std::byte>>;
};

// ---------------------------------------------------------------------------
// PreparedPath — where a key goes in one version of the tree, found before
// the write that uses it, outside the write lock: the child index taken at
// each inner level, the leaf reached and, for a key absent from that leaf,
// its place there. A write on a later version replays the indices instead of
// comparing the key at every level, and skips the placing read, when
// TransientBlindBTree::route shows they still lead to the key's leaf.
//
// The leaf is named by its address, kept as an integer, and its tag, the
// session that created it. Nothing keeps the version alive, so by the time
// the path is replayed the leaf may be freed (a later commit copied it and
// the last version holding it was released) and its memory reused for
// another node. The replay reads only nodes it reaches from the live root,
// and compares their address and tag with these: a live node at that
// address with that tag is the leaf itself, since tags are never reissued,
// a node keeps its tag for life, and the leaf's session ended before the
// version holding it was published, so no later node carries its tag.
// Pinning the version instead would keep a head whose flush failed alive,
// and resume() cannot derive from a published state while a successor of
// it is alive.
// ---------------------------------------------------------------------------
// Where a key is, or belongs, in a leaf. For an absent key, `j` is its crit
// bit against the candidate, and `after` says whether it sorts after the
// candidate's run (the keys that share bits [0, j) with it) or before it.
export struct LeafPos {
  std::uint32_t idx{0};
  bool exact{false};
  bool after{false};
  std::uint32_t j{0};
};

export struct PreparedPath {
  static constexpr std::size_t kMaxDepth = 12;
  std::array<std::uint16_t, kMaxDepth> idx{};
  std::uint8_t depth{0};
  std::uintptr_t leaf{0};  // 0: no path (an empty or too deep tree)
  std::uint64_t leaf_tag{0};
  // Where the key is or belongs in `leaf`, if the path was placed. A key
  // present there (pos->exact) is at `found`, whose value size the caller's
  // resolver read with it: the section replaces it in the unchanged leaf
  // and accounts for what it displaced without reading the record again.
  std::optional<LeafPos> pos;
  BlindRef found{};
  std::uint32_t found_value_size{0};
  // Whether `displaced`, what a write down this path replaced, is the
  // record it found at P: its value size is then found_value_size.
  [[nodiscard]] auto displaced_found(BlindRef displaced) const noexcept
      -> bool {
    if (!pos) return false;
    if (!pos->exact) return false;
    return displaced == found;
  }
};

// The leaf one plan's last path write left (`now`), as of the tree's write
// count `write`. One per plan, kept by the caller across the plan's writes:
// every path of a plan was prepared in one version, so while the tree has
// taken no write since, a path whose indices lead to `now` is one whose
// indices led to the leaf `now` was copied from. One walk reaches one node.
export struct PathFollow {
  std::uintptr_t now{0};
  std::uint64_t write{0};
};

// A node's address as an integer: what PreparedPath and PathFollow keep, so
// that a path to a node since freed holds no pointer to it.
export template <typename Node>
[[nodiscard]] auto node_address(const Node *n) noexcept -> std::uintptr_t {
  return std::bit_cast<std::uintptr_t>(n);
}

// Path writes that replayed their path, and ones that went by key because
// it no longer led to their leaf.
export struct PathStats {
  std::uint64_t replayed{0};
  std::uint64_t missed{0};
};

export template <std::size_t LeafBytes> class PersistentBlindBTree;
export template <std::size_t LeafBytes> class TransientBlindBTree;
export template <std::size_t LeafBytes> class BlindBTreeIterator;
export template <std::size_t LeafBytes> class BlindBulkLoader;

namespace blind_detail {

using Bytes = std::span<const std::byte>;
using N = btree_detail::Node<BlindRef>;

export inline constexpr std::uint32_t kNoCrit = 0xFFFF'FFFFu;

// Keys are compared as bit strings in which every byte is preceded by a 1
// and the end of the key is a 0, then 0 forever. The encoding keeps
// byte-lexicographic order and makes a key and its prefix differ ("ab" vs
// "ab\0" differ at the continuation bit of the third byte).
//
// A bit position is written byte << 4 | r: r = 0 is the byte's continuation
// bit, r = 1..8 its bits from the most significant. Positions compare in bit
// order, a search splits one with a shift and a mask instead of a division
// by 9, and the largest (65,534 << 4 | 8) fits the 20 bits a leaf stores.
export inline constexpr std::uint32_t kPosShift = 4;

// `p` must be an encodable position (r <= 8): every crit bit is.
export inline auto bit(Bytes k, std::uint32_t p) noexcept -> std::uint32_t {
  const std::size_t i = p >> kPosShift;
  const auto r = p & 15u;
  assert(r <= 8 && "bit position with r > 8 is not encodable");
  if (i >= k.size())
    return 0;
  if (r == 0)
    return 1;
  return (std::to_integer<std::uint32_t>(k[i]) >> (8 - r)) & 1u;
}

// The first bit where a and b differ, or kNoCrit if they are equal.
export inline auto crit(Bytes a, Bytes b) noexcept -> std::uint32_t {
  const auto cpl = btree_detail::common_prefix_length(a, b);
  if (cpl == a.size() && cpl == b.size())
    return kNoCrit;
  const auto base = static_cast<std::uint32_t>(cpl << kPosShift);
  if (cpl == a.size() || cpl == b.size())
    return base; // the shorter key ends: its continuation bit is 0
  const auto x = std::to_integer<std::uint8_t>(a[cpl] ^ b[cpl]);
  return base + 1 + static_cast<std::uint32_t>(std::countl_zero(x));
}

// A 24-bit hash of the whole key. Not used for ordering: it lets a lookup
// reject a candidate that is not the key without reading it. Every lookup
// and write computes one, so it is a few multiplies over 8-byte words,
// inlined, rather than a library call. Words are loaded in native byte
// order: fingerprints live only in memory, rebuilt with the tree at recovery.
export inline auto fingerprint(Bytes k) noexcept -> std::uint32_t {
  constexpr std::uint64_t kMul = 0x9E37'79B9'7F4A'7C15u;
  auto short_word = [](const std::byte *p, std::size_t n) {
    std::uint64_t w = 0;
    for (std::size_t i = 0; i < n; ++i)
      w |= std::uint64_t{std::to_integer<std::uint8_t>(p[i])} << (8 * i);
    return w;
  };
  auto load = [](const std::byte *p) {
    std::uint64_t w;
    std::memcpy(&w, p, sizeof w);
    return w;
  };
  std::uint64_t h = k.size() * kMul;
  if (k.size() < 8) {
    h = (h ^ short_word(k.data(), k.size())) * kMul;
  } else {
    std::size_t i = 0;
    for (; i + 8 <= k.size(); i += 8)
      h = (h ^ load(k.data() + i)) * kMul;
    // The tail as the key's last eight bytes, overlapping the word before:
    // one load instead of assembling a short word byte by byte.
    if (i < k.size())
      h = (h ^ load(k.data() + k.size() - 8)) * kMul;
  }
  h ^= h >> 29;
  h *= kMul;
  return static_cast<std::uint32_t>(h >> 40);
}

// ---------------------------------------------------------------------------
// Leaf<LeafBytes> — the layout of a blind leaf. A blind leaf is a btree Node
// with is_leaf set (so the version chain and BuildSession handle it like any
// other node) whose bytes after the header are an index and two arrays
// instead of slots and a heap, 12 bytes per entry:
//
//   top[15]    u8   the top four levels of the leaf's trie (below)
//   meta[cap]  u32  crit:20 | fp_lo:12    crit against the previous entry;
//                                        unused at index 0
//   loc[cap]   u64  file_id:20 | offset:32 | fp_hi:12
//
// Capacity follows from the allocation size, so LeafBytes should be a malloc
// size class.
//
// A point lookup (find) compares every meta word's fp_lo with the query's,
// a fixed number of vector compares, and reads the key behind each match:
// no walk, no branch on data. Placing a key (position) needs the trie. The
// sorted keys and their crit bits imply a Patricia trie whose root is the
// boundary with the smallest crit bit, and every subtree of which is a
// contiguous range of entries. top holds that trie's first four levels in
// heap order (the children of slot k are 2k+1 and 2k+2): the index of the
// boundary at the root of each range, 0 for a range of fewer than two
// entries. The walk takes four bit tests down it and scans only the range
// it lands in — about a sixteenth of a leaf of random keys — instead of the
// whole leaf.
// ---------------------------------------------------------------------------
export template <std::size_t LeafBytes> struct Leaf {
  static constexpr std::size_t kHeader = N::header_bytes();
  static constexpr std::size_t kIndexSlots = 15;
  static constexpr std::size_t kIndexBytes = 16;
  static constexpr std::size_t kIndexOff = kHeader;
  static constexpr std::size_t kMetaOff = kHeader + kIndexBytes;
  static constexpr std::size_t kCap =
      (LeafBytes - kMetaOff - 4) / 12;
  static constexpr std::size_t kLocOff = (kMetaOff + 4 * kCap + 7) / 8 * 8;
  static_assert(LeafBytes % 16 == 0);
  static_assert(kLocOff + 8 * kCap <= LeafBytes);
  static_assert(kCap >= 4 && kCap < 256, "top indexes entries with a byte");

  // Two parallel arrays: one leaf's, or a scratch copy during a split.
  struct Arrays {
    std::uint32_t *meta;
    std::uint64_t *loc;
  };

  [[nodiscard]] static auto arrays(N *n) noexcept -> Arrays {
    auto *b = n->bytes();
    return {btree_detail::as_ptr<std::uint32_t>(b + kMetaOff),
            btree_detail::as_ptr<std::uint64_t>(b + kLocOff)};
  }
  [[nodiscard]] static auto meta(const N *n) noexcept -> const std::uint32_t * {
    return btree_detail::as_ptr<std::uint32_t>(n->bytes() + kMetaOff);
  }
  [[nodiscard]] static auto loc(const N *n) noexcept -> const std::uint64_t * {
    return btree_detail::as_ptr<std::uint64_t>(n->bytes() + kLocOff);
  }
  [[nodiscard]] static auto top(N *n) noexcept -> std::uint8_t * {
    return btree_detail::as_ptr<std::uint8_t>(n->bytes() + kIndexOff);
  }
  [[nodiscard]] static auto top(const N *n) noexcept -> const std::uint8_t * {
    return btree_detail::as_ptr<std::uint8_t>(n->bytes() + kIndexOff);
  }

  // The index `top` should hold for the leaf's current entries.
  static void compute_index(const N *n, std::uint8_t *out) noexcept {
    const auto *m = meta(n);
    std::uint32_t lo[kIndexSlots]{};
    std::uint32_t hi[kIndexSlots]{};
    hi[0] = n->count;
    for (std::size_t k = 0; k < kIndexSlots; ++k) {
      out[k] = 0;
      if (hi[k] - lo[k] < 2)
        continue;
      // The root of [lo, hi) is its boundary with the smallest crit bit;
      // within one subtree that boundary is unique.
      auto r = lo[k] + 1;
      auto best = m[r] >> 12;
      for (auto i = r + 1; i < hi[k]; ++i) {
        const auto p = m[i] >> 12;
        if (p < best) {
          best = p;
          r = i;
        }
      }
      out[k] = static_cast<std::uint8_t>(r);
      if (2 * k + 2 < kIndexSlots) {
        lo[2 * k + 1] = lo[k];
        hi[2 * k + 1] = r;
        lo[2 * k + 2] = r;
        hi[2 * k + 2] = hi[k];
      }
    }
  }
  // Called after every change to a leaf's entries.
  static void build_index(N *n) noexcept { compute_index(n, top(n)); }

  [[nodiscard]] static auto crit_at(const N *n, std::uint32_t i) noexcept
      -> std::uint32_t {
    return meta(n)[i] >> 12;
  }
  [[nodiscard]] static auto fp_at(const N *n, std::uint32_t i) noexcept
      -> std::uint32_t {
    return static_cast<std::uint32_t>((loc(n)[i] & 0xFFFu) << 12) |
           (meta(n)[i] & 0xFFFu);
  }
  [[nodiscard]] static auto ref_of(std::uint64_t l) noexcept -> BlindRef {
    return {static_cast<std::uint32_t>(l >> 44),
            static_cast<std::uint32_t>(l >> 12)};
  }
  [[nodiscard]] static auto ref_at(const N *n, std::uint32_t i) noexcept
      -> BlindRef {
    return ref_of(loc(n)[i]);
  }

  static void write(Arrays a, std::uint32_t i, std::uint32_t crit_bit,
                    std::uint32_t fp, BlindRef ref) noexcept {
    a.meta[i] = (crit_bit << 12) | (fp & 0xFFFu);
    a.loc[i] = (std::uint64_t{ref.file_id} << 44) |
               (std::uint64_t{ref.offset} << 12) | (fp >> 12);
  }
  // Replaces the record, keeping the crit bit and the fingerprint.
  static void set_ref(N *n, std::uint32_t i, BlindRef ref) noexcept {
    auto a = arrays(n);
    a.loc[i] = (std::uint64_t{ref.file_id} << 44) |
               (std::uint64_t{ref.offset} << 12) | (a.loc[i] & 0xFFFu);
  }
  static void set_crit(Arrays a, std::uint32_t i, std::uint32_t crit_bit) noexcept {
    a.meta[i] = (crit_bit << 12) | (a.meta[i] & 0xFFFu);
  }
  static void copy(Arrays dst, std::uint32_t to, Arrays src, std::uint32_t from,
                   std::uint32_t n) noexcept {
    std::memmove(dst.meta + to, src.meta + from, n * sizeof(std::uint32_t));
    std::memmove(dst.loc + to, src.loc + from, n * sizeof(std::uint64_t));
  }

  // The blind search: a walk of the Patricia trie the sorted keys and their
  // crit bits imply. The index takes it down four levels; the range left is
  // one subtree, walked in one branch-free pass. `s` is the crit bit of the
  // last left turn still in force; boundaries at or above it are that node's
  // right subtree, which the search did not enter. A right turn enters a
  // subtree and resets it.
  [[nodiscard]] static auto candidate(const N *n, Bytes q) noexcept
      -> std::uint32_t {
    const auto *m = meta(n);
    const auto *t = top(n);
    std::uint32_t lo = 0;
    std::uint32_t hi = n->count;
    for (std::size_t k = 0; k < kIndexSlots && t[k] != 0;) {
      const std::uint32_t r = t[k];
      if (bit(q, m[r] >> 12) != 0) {
        lo = r;
        k = 2 * k + 2;
      } else {
        hi = r;
        k = 2 * k + 1;
      }
    }
    const std::size_t len = q.size();
    const std::byte zero{};
    const std::byte *d = len > 0 ? q.data() : &zero;
    const std::size_t last = len > 0 ? len - 1 : 0;
    std::uint32_t c = lo;
    std::uint32_t s = kNoCrit;
    for (std::uint32_t i = lo + 1; i < hi; ++i) {
      const auto p = m[i] >> 12;
      const std::size_t bi = p >> kPosShift;
      const auto r = p & 15u;
      const auto byte = std::to_integer<std::uint32_t>(d[std::min(bi, last)]);
      const auto enc = bi < len ? (0x100u | byte) : 0u;
      const auto right = (enc >> (8 - r)) & 1u;
      const bool on_path = p < s;
      c = (on_path && right != 0) ? i : c;
      // p | -right is kNoCrit on a right turn and p on a left one. Written
      // as a mask so it stays a select: right is a coin flip per entry, and
      // clang compiles the equivalent ternary to a branch.
      static_assert(kNoCrit == ~0u);
      s = on_path ? (p | (0u - right)) : s;
    }
    return c;
  }

  // Entries whose low twelve fingerprint bits are a given value, as a
  // bitmask in index order. All kCap meta words are compared, a fixed
  // number of vector compares with no loop or branch on data, and the mask
  // is then cut at count: the words past count are stale or garbage. The
  // reads stay inside the leaf (static_assert below).
  static constexpr std::size_t kMaskWords = (kCap + 63) / 64;
  struct Matches {
    std::uint64_t w[kMaskWords]{};
  };
  // Rounded up to 16 words: the widest group any kernel below takes at once.
  static constexpr std::size_t kMetaWordsRead = (kCap + 15) / 16 * 16;
  static_assert(kMetaOff + 4 * kMetaWordsRead <= LeafBytes,
                "the fingerprint scan reads whole vectors of meta");

  [[nodiscard]] static auto fp_lo_matches(const N *n,
                                          std::uint32_t fp_lo) noexcept
      -> Matches {
    const auto *m = meta(n);
    Matches out;
    // fp_lo occupies the low twelve bits of a meta word; shifting the crit
    // bits out lets one compare test the whole word.
    const auto want = fp_lo << 20;
#if defined(__AVX2__)
    const auto w = _mm256_set1_epi32(static_cast<int>(want));
    for (std::size_t v = 0; v < kMetaWordsRead / 8; ++v) {
      __m256i x;
      std::memcpy(&x, m + 8 * v, sizeof x);
      const auto eq = _mm256_cmpeq_epi32(_mm256_slli_epi32(x, 20), w);
      const auto bits = static_cast<std::uint64_t>(
          _mm256_movemask_ps(_mm256_castsi256_ps(eq)));
      out.w[8 * v / 64] |= bits << (8 * v % 64);
    }
#elif defined(__SSE2__)
    const auto w = _mm_set1_epi32(static_cast<int>(want));
    for (std::size_t v = 0; v < kMetaWordsRead / 4; ++v) {
      __m128i x;
      std::memcpy(&x, m + 4 * v, sizeof x);
      const auto eq = _mm_cmpeq_epi32(_mm_slli_epi32(x, 20), w);
      const auto bits =
          static_cast<std::uint64_t>(_mm_movemask_ps(_mm_castsi128_ps(eq)));
      out.w[4 * v / 64] |= bits << (4 * v % 64);
    }
#elif defined(__ARM_NEON) && defined(__aarch64__)
    // NEON has no movemask. Four compares are masked to disjoint bit
    // positions, OR-ed, and reduced with one horizontal add per sixteen
    // entries: the vector-to-scalar move is the expensive step here, so it
    // happens five times for an 80-entry leaf rather than twenty.
    const auto w = vdupq_n_u32(want);
    const uint32x4_t lane_bits[4] = {{1u << 0, 1u << 1, 1u << 2, 1u << 3},
                                     {1u << 4, 1u << 5, 1u << 6, 1u << 7},
                                     {1u << 8, 1u << 9, 1u << 10, 1u << 11},
                                     {1u << 12, 1u << 13, 1u << 14, 1u << 15}};
    for (std::size_t g = 0; g < kMetaWordsRead / 16; ++g) {
      auto acc = vdupq_n_u32(0);
      for (std::size_t j = 0; j < 4; ++j) {
        uint32x4_t x;
        std::memcpy(&x, m + 16 * g + 4 * j, sizeof x);
        const auto eq = vceqq_u32(vshlq_n_u32(x, 20), w);
        acc = vorrq_u32(acc, vandq_u32(eq, lane_bits[j]));
      }
      const auto bits = std::uint64_t{vaddvq_u32(acc)};
      out.w[16 * g / 64] |= bits << (16 * g % 64);
    }
#else
    for (std::size_t i = 0; i < kCap; ++i)
      out.w[i / 64] |= std::uint64_t{(m[i] << 20) == want} << (i % 64);
#endif
    // Cut at count, without a branch on it.
    for (std::size_t k = 0; k < kMaskWords; ++k) {
      const auto n_bits = std::min<std::size_t>(
          n->count > 64 * k ? n->count - 64 * k : 0, 64);
      out.w[k] &= n_bits == 64 ? ~std::uint64_t{0}
                               : (std::uint64_t{1} << n_bits) - 1;
    }
    return out;
  }

  // Index of `q` in the leaf, if present. A point lookup does not walk the
  // trie: it scans the fingerprints, whose cost is fixed per leaf, and
  // reads the key of each entry with the query's full fingerprint, in
  // index order, until one is the query. That is one read when `q` is
  // present and none when it is absent, unless fingerprints collide.
  template <BlindKeyResolver R>
  [[nodiscard]] static auto find(const N *n, Bytes q, std::uint32_t fpq, R &res)
      -> std::optional<std::uint32_t> {
    const auto hits = fp_lo_matches(n, fpq & 0xFFFu);
    const auto fp_hi = fpq >> 12;
    for (std::size_t k = 0; k < kMaskWords; ++k) {
      for (auto bits = hits.w[k]; bits != 0; bits &= bits - 1) {
        const auto i = static_cast<std::uint32_t>(
            64 * k + static_cast<std::size_t>(std::countr_zero(bits)));
        if ((loc(n)[i] & 0xFFFu) != fp_hi)
          continue;
        const Bytes kc = res.key_at(ref_at(n, i));
        if (btree_detail::compare_bytes(kc, q) == 0)
          return i;
      }
    }
    return std::nullopt;
  }

  // Index of the entry whose record is `ref`, among those with the query's
  // full fingerprint. Reads nothing. `ref` must be a record of the query
  // key — some version of it: a record holds one key, so an entry that
  // points at it is the query's, whatever other entries share its
  // fingerprint.
  [[nodiscard]] static auto find_at(const N *n, std::uint32_t fpq,
                                    BlindRef ref) noexcept
      -> std::optional<std::uint32_t> {
    const auto hits = fp_lo_matches(n, fpq & 0xFFFu);
    const auto fp_hi = fpq >> 12;
    for (std::size_t k = 0; k < kMaskWords; ++k) {
      for (auto bits = hits.w[k]; bits != 0; bits &= bits - 1) {
        const auto i = static_cast<std::uint32_t>(
            64 * k + static_cast<std::size_t>(std::countr_zero(bits)));
        if ((loc(n)[i] & 0xFFFu) == fp_hi && ref_at(n, i) == ref)
          return i;
      }
    }
    return std::nullopt;
  }

  // Where `q` is or belongs (LeafPos).
  using Pos = LeafPos;

  // One read unless the leaf is empty. The run argument: j cannot be a crit
  // bit on the candidate's path, or the search would have followed q's bit
  // there, so no boundary inside the run has crit j and q sorts at one of
  // its ends.
  template <BlindKeyResolver R>
  [[nodiscard]] static auto position(const N *n, Bytes q, std::uint32_t fpq,
                                     R &res) -> Pos {
    if (n->count == 0)
      return {};
    const auto c = candidate(n, q);
    const Bytes kc = res.key_at(ref_at(n, c));
    const auto j = crit(q, kc);
    if (j == kNoCrit) {
      assert(fp_at(n, c) == fpq);
      (void)fpq;
      return {c, true, false, 0};
    }
    auto a = c;
    while (a > 0 && crit_at(n, a) > j)
      --a;
    auto b = c + 1;
    while (b < n->count && crit_at(n, b) > j)
      ++b;
    if (bit(q, j) != 0)
      return {b, false, true, j};
    return {a, false, false, j};
  }

  // Inserts at p.idx into arrays holding `count` entries. Only the new entry
  // and at most one neighbour's crit bit change.
  static void insert_into(Arrays a, std::uint32_t count, const Pos &p,
                          std::uint32_t fpq, BlindRef ref) noexcept {
    copy(a, p.idx + 1, a, p.idx, count - p.idx);
    if (p.after) {
      // After the run: q differs from its predecessor at j; the key after it
      // differed from the run at a lower bit, which is also its bit against q.
      write(a, p.idx, p.j, fpq, ref);
    } else {
      // Before the run: q takes the boundary the run's first key had, and
      // that key now differs from q at j.
      const auto inherited = p.idx > 0 ? (a.meta[p.idx + 1] >> 12) : 0u;
      write(a, p.idx, inherited, fpq, ref);
      if (p.idx + 1 <= count)
        set_crit(a, p.idx + 1, p.j);
    }
  }

  // The first difference between two keys is the smallest first difference
  // between any adjacent pair between them, so erasing needs no read.
  static void remove_at(N *n, std::uint32_t i) noexcept {
    auto a = arrays(n);
    if (i > 0 && i + 1 < n->count)
      set_crit(a, i + 1, std::min(a.meta[i] >> 12, a.meta[i + 1] >> 12));
    copy(a, i, a, i + 1, n->count - i - 1);
    --n->count;
    n->last_pos = N::kNoLastPos;
    build_index(n);
  }

  // The meta words fp_lo_matches reads start zeroed: it compares all of
  // them, including ones past count that no entry has written yet, and
  // those must be defined values even though the mask then drops them.
  [[nodiscard]] static auto allocate(std::uint64_t tag) -> N * {
    auto *n = N::allocate(LeafBytes, true, tag, {});
    std::memset(n->bytes() + kMetaOff, 0, 4 * kMetaWordsRead);
    return n;
  }
};

// Checks the limits of what a leaf entry can store.
inline void check_ref(Bytes key, BlindRef ref) {
  if (key.size() > kBTreeMaxKeyBytes)
    throw std::length_error{"BlindBTree: key exceeds 65535 bytes"};
  if (ref.file_id > kBlindMaxFileId)
    throw std::out_of_range{"BlindBTree: file_id exceeds 20 bits"};
}

// ---------------------------------------------------------------------------
// BlindSession<LeafBytes> — a BuildSession whose leaf steps are blind. The
// descent, the inner-node path copy and splits, and node ownership are the
// base's; this adds only what a blind leaf does differently.
// ---------------------------------------------------------------------------
export template <std::size_t LeafBytes>
class BlindSession : public btree_detail::BuildSession<BlindRef> {
  using Base = btree_detail::BuildSession<BlindRef>;
  using L = Leaf<LeafBytes>;

public:
  using Result = Base::Result;

  // Each write runs through the base's write(), which moves `root`.
  template <BlindKeyResolver R, typename Pred>
  auto upsert(N *&root, Bytes key, BlindRef ref, R &res, Pred &should_replace)
      -> Result {
    return this->write(root, [&]() -> Result {
      displaced_.reset();
      const auto fpq = fingerprint(key);
      if (!root) {
        auto *leaf = L::allocate(tag_);
        L::write(L::arrays(leaf), 0, 0, fpq, ref);
        leaf->count = 1;
        L::build_index(leaf);
        return {leaf, nullptr, true, true};
      }
      auto step = [&](N *leaf) {
        return upsert_leaf(leaf, key, fpq, ref, res, should_replace);
      };
      return this->descend_upsert(root, key, step);
    });
  }

  // The path writes: as the writes by key, down the child indices `p` recorded,
  // which the caller has checked lead to the key's leaf
  // (TransientBlindBTree::route). They record the leaf they leave in
  // last_leaf(). For upsert, at_pos says the leaf reached is the one `p` was
  // prepared in, unchanged since: the key is where `p` says, present
  // (replaced in place) or absent (inserted there), without the read that
  // finds it.
  template <BlindKeyResolver R, typename Pred>
  auto upsert(N *&root, Bytes key, BlindRef ref, R &res, Pred &should_replace,
              const PreparedPath &p, bool at_pos) -> Result {
    return this->write(root, [&]() -> Result {
      displaced_.reset();
      const auto fpq = fingerprint(key);
      auto step = tracked([&](N *leaf) {
        if (!at_pos)
          return upsert_leaf(leaf, key, fpq, ref, res, should_replace);
        if (p.pos->exact)
          return replace_index(leaf, p.pos->idx, ref, should_replace);
        return place_absent(leaf, *p.pos, key, fpq, ref, res);
      });
      return this->descend_upsert_by(root, by_path(p), 0, step);
    });
  }
  auto replace_at(N *&root, Bytes key, BlindRef from, BlindRef to,
                  const PreparedPath &p) -> Result {
    return this->write(root, [&]() -> Result {
      displaced_.reset();
      auto step = tracked(replace_step(key, from, to));
      return this->descend_upsert_by(root, by_path(p), 0, step);
    });
  }
  auto erase_at(N *&root, Bytes key, BlindRef from, const PreparedPath &p)
      -> Result {
    return this->write(root, [&]() -> Result {
      displaced_.reset();
      auto step = tracked(erase_at_step(key, from));
      return this->descend_erase_by(root, by_path(p), 0, step);
    });
  }
  // The leaf the last path write changed without splitting it, as it is
  // now; null after a split, an emptied leaf or a write that changed nothing.
  [[nodiscard]] auto last_leaf() const noexcept -> const N * {
    return last_leaf_;
  }

  template <BlindKeyResolver R>
  auto erase(N *&root, Bytes key, R &res) -> Result {
    return this->write(root, [&]() -> Result {
      displaced_.reset();
      if (!root)
        return {nullptr, nullptr, false, false};
      const auto fpq = fingerprint(key);
      auto step = [&](N *leaf) -> Result {
        const auto idx = L::find(leaf, key, fpq, res);
        if (!idx)
          return {leaf, nullptr, false, false};
        return remove_entry(leaf, *idx);
      };
      return this->descend_erase(root, key, step);
    });
  }

  // Points key's entry at `to` if it points at `from`; otherwise changes
  // nothing. No read: see Leaf::find_at.
  auto replace_at(N *&root, Bytes key, BlindRef from, BlindRef to) -> Result {
    return this->write(root, [&]() -> Result {
      displaced_.reset();
      if (!root)
        return {nullptr, nullptr, false, false};
      auto step = replace_step(key, from, to);
      return this->descend_upsert(root, key, step);
    });
  }

  // Erases key's entry if it points at `from`; otherwise changes nothing.
  auto erase_at(N *&root, Bytes key, BlindRef from) -> Result {
    return this->write(root, [&]() -> Result {
      displaced_.reset();
      if (!root)
        return {nullptr, nullptr, false, false};
      auto step = erase_at_step(key, from);
      return this->descend_erase(root, key, step);
    });
  }

private:
  static auto by_path(const PreparedPath &p) {
    return [&p](const N *, std::size_t depth) -> std::uint32_t {
      return p.idx[depth];
    };
  }

  // The leaf steps of replace_at and erase_at, by key or by path.
  auto replace_step(Bytes key, BlindRef from, BlindRef to) {
    return [this, fpq = fingerprint(key), from, to](N *leaf) -> Result {
      const auto idx = L::find_at(leaf, fpq, from);
      if (!idx)
        return {leaf, nullptr, false, false};
      auto *n = own_leaf(leaf);
      L::set_ref(n, *idx, to);
      displaced_ = from;
      return {n, nullptr, true, false};
    };
  }
  auto erase_at_step(Bytes key, BlindRef from) {
    return [this, fpq = fingerprint(key), from](N *leaf) -> Result {
      const auto idx = L::find_at(leaf, fpq, from);
      if (!idx)
        return {leaf, nullptr, false, false};
      return remove_entry(leaf, *idx);
    };
  }
  // Wraps a path write's leaf step to record what it leaves in last_leaf_.
  template <typename Step> auto tracked(Step step) {
    last_leaf_ = nullptr;
    return [this, step](N *leaf) mutable -> Result {
      const auto r = step(leaf);
      last_leaf_ = r.changed && !r.right ? r.node : nullptr;
      return r;
    };
  }

  const N *last_leaf_{nullptr};

  auto remove_entry(N *leaf, std::uint32_t idx) -> Result {
    displaced_ = L::ref_at(leaf, idx);
    auto *n = own_leaf(leaf);
    L::remove_at(n, idx);
    if (n->count == 0) {
      btree_detail::note_transition(btree_detail::Transition::kLeafEmptied);
      discard(n);
      return {nullptr, nullptr, true, false};
    }
    return {n, nullptr, true, false};
  }

  // The base's own() clones a slotted page; a leaf is
  // cloned by copying its arrays.
  auto own_leaf(N *leaf) -> N * {
    if (owns(leaf))
      return leaf;
    auto *fresh = L::allocate(tag_);
    L::copy(L::arrays(fresh), 0, L::arrays(leaf), 0, leaf->count);
    std::memcpy(L::top(fresh), L::top(leaf), L::kIndexBytes);
    fresh->count = leaf->count;
    fresh->last_pos = leaf->last_pos;
    discard(leaf);
    return fresh;
  }

  template <BlindKeyResolver R, typename Pred>
  auto upsert_leaf(N *leaf, Bytes key, std::uint32_t fpq, BlindRef ref, R &res,
                   Pred &should_replace) -> Result {
    const auto p = L::position(leaf, key, fpq, res);
    if (p.exact)
      return replace_index(leaf, p.idx, ref, should_replace);
    return place_absent(leaf, p, key, fpq, ref, res);
  }

  // Points the entry at `idx`, the key's, at `ref` if should_replace agrees.
  template <typename Pred>
  auto replace_index(N *leaf, std::uint32_t idx, BlindRef ref,
                     Pred &should_replace) -> Result {
    const auto existing = L::ref_at(leaf, idx);
    if (!should_replace(existing, ref))
      return {leaf, nullptr, false, false};
    auto *n = own_leaf(leaf);
    L::set_ref(n, idx, ref);
    displaced_ = existing;
    return {n, nullptr, true, false};
  }

  // Inserts an absent key at its place `p` in `leaf`, splitting a full leaf.
  template <BlindKeyResolver R>
  auto place_absent(N *leaf, const typename L::Pos &p, Bytes key,
                    std::uint32_t fpq, BlindRef ref, R &res) -> Result {
    if (leaf->count < L::kCap) {
      auto *n = own_leaf(leaf);
      L::insert_into(L::arrays(n), n->count, p, fpq, ref);
      ++n->count;
      n->last_pos = static_cast<std::uint16_t>(p.idx);
      L::build_index(n);
      return {n, nullptr, true, true};
    }
    return split_leaf(leaf, p, key, fpq, ref, res);
  }

  // Splits a full leaf plus the new entry into two. The crit bit at the
  // split is already known, so the separator's length is too; its bytes are
  // the right half's first key, which is read unless it is the new key.
  template <BlindKeyResolver R>
  auto split_leaf(N *leaf, const typename L::Pos &p, Bytes key,
                  std::uint32_t fpq, BlindRef ref, R &res) -> Result {
    btree_detail::note_transition(btree_detail::Transition::kLeafSplit);
    constexpr auto kCap = static_cast<std::uint32_t>(L::kCap);
    std::uint32_t meta[kCap + 1];
    std::uint64_t loc[kCap + 1];
    const typename L::Arrays tmp{meta, loc};
    L::copy(tmp, 0, L::arrays(leaf), 0, leaf->count);
    L::insert_into(tmp, leaf->count, p, fpq, ref);
    const auto total = kCap + 1;
    // In order of preference:
    //   1. an ascending stream appending to the leaf starts the right leaf
    //      with the new key, so the left one stays full;
    //   2. an ascending stream about to run into another key family (the
    //      next key shares 8 bytes fewer with the new key than its
    //      predecessor does) ends the left leaf with the new key: the stream
    //      goes on filling leaves of its own instead of carrying the other
    //      family along and leaving a half-full leaf at every split;
    //   3. a descending stream splits after the first entry;
    //   4. otherwise halves. A short ascending run in the middle of a leaf
    //      (every key_N after key_N/10) is no evidence of a stream.
    constexpr std::uint32_t kFamilyGap = 8u << kPosShift;
    const bool ascending = leaf->last_pos != N::kNoLastPos &&
                           p.idx > leaf->last_pos &&
                           p.idx <= leaf->last_pos + 2u;
    std::uint32_t m = total / 2;
    if (ascending && p.idx + 1 < total &&
        (meta[p.idx + 1] >> 12) + kFamilyGap <= (meta[p.idx] >> 12))
      m = p.idx + 1;
    else if (ascending)
      m = std::max(p.idx, total / 2);
    else if (p.idx == 0 && leaf->last_pos == 0)
      m = 1;
    m = std::clamp<std::uint32_t>(m, 1, total - 1);

    // The separator read can throw (a read error) and so can its copy: both
    // run before the leaves are allocated, so a failure leaks neither.
    const auto cut = std::size_t{meta[m] >> 12 >> kPosShift} + 1;
    const Bytes first_right =
        m == p.idx ? key : res.key_at(L::ref_of(loc[m]));
    assert(cut <= first_right.size());
    sep_.assign(first_right.begin(),
                first_right.begin() + static_cast<std::ptrdiff_t>(cut));

    auto *left = L::allocate(tag_);
    L::copy(L::arrays(left), 0, tmp, 0, m);
    left->count = m;
    auto *right = L::allocate(tag_);
    L::copy(L::arrays(right), 0, tmp, m, total - m);
    right->count = total - m;
    L::set_crit(L::arrays(right), 0, 0);
    L::build_index(left);
    L::build_index(right);
    if (p.idx < m)
      left->last_pos = static_cast<std::uint16_t>(p.idx);
    else
      right->last_pos = static_cast<std::uint16_t>(p.idx - m);
    discard(leaf);
    return {left, right, true, true};
  }
};

// Lookup shared by the persistent and transient trees.
template <std::size_t LeafBytes, BlindKeyResolver R>
auto find_ref(const N *cur, Bytes key, R &res) -> std::optional<BlindRef> {
  if (!cur)
    return std::nullopt;
  while (!cur->is_leaf)
    cur = cur->child(cur->child_index(key));
  const auto idx = Leaf<LeafBytes>::find(cur, key, fingerprint(key), res);
  if (!idx)
    return std::nullopt;
  return Leaf<LeafBytes>::ref_at(cur, *idx);
}

// Whether key's entry points at `ref`. No read.
template <std::size_t LeafBytes>
auto holds_ref(const N *cur, Bytes key, BlindRef ref) -> bool {
  if (!cur)
    return false;
  while (!cur->is_leaf)
    cur = cur->child(cur->child_index(key));
  return Leaf<LeafBytes>::find_at(cur, fingerprint(key), ref).has_value();
}

} // namespace blind_detail

// ---------------------------------------------------------------------------
// BlindBTreeIterator<LeafBytes> — an in-order cursor over one version.
//
// Advancing is in memory. operator* is the record reference; the key is not
// in the tree, so key(resolver) reads it (one read per call).
// ---------------------------------------------------------------------------
export template <std::size_t LeafBytes> class BlindBTreeIterator {
  using N = blind_detail::N;
  using L = blind_detail::Leaf<LeafBytes>;
  using Bytes = blind_detail::Bytes;

public:
  using iterator_category = std::bidirectional_iterator_tag;
  using value_type = BlindRef;
  using difference_type = std::ptrdiff_t;

  BlindBTreeIterator() = default;

  auto operator*() const -> BlindRef {
    const auto &f = stack_.back();
    return L::ref_at(f.node, f.idx);
  }
  // Valid until the next call on `res`.
  template <BlindKeyResolver R> [[nodiscard]] auto key(R &res) const -> Bytes {
    return res.key_at(**this);
  }

  auto operator++() -> BlindBTreeIterator & {
    advance();
    return *this;
  }
  // --end() is the last entry; --begin() is end.
  auto operator--() -> BlindBTreeIterator & {
    retreat();
    return *this;
  }
  auto operator==(std::default_sentinel_t) const noexcept -> bool {
    return stack_.empty();
  }
  // Entries from here up to, not including, `end` — an iterator over the
  // same version at or after this one — counted from leaf sizes, no further
  // than `limit`. Reads no key: the only reads are the ones that positioned
  // the two iterators.
  [[nodiscard]] auto count_until(const BlindBTreeIterator &end,
                                 std::size_t limit) const -> std::size_t {
    return btree_detail::count_entries(stack_, end.stack_, limit);
  }
  // Whether this position comes before `o`'s, an iterator over the same
  // version. Reads no key.
  [[nodiscard]] auto before(const BlindBTreeIterator &o) const noexcept
      -> bool {
    if (stack_.empty() || o.stack_.empty())
      return !stack_.empty();
    // One version's frames start at one root, and part at the first index
    // that differs.
    for (std::size_t i = 0; i < stack_.size() && i < o.stack_.size(); ++i) {
      if (stack_[i].idx != o.stack_[i].idx)
        return stack_[i].idx < o.stack_[i].idx;
    }
    return false;
  }
  // `o` is over another version. Where both stand at the same place in a
  // node the versions share, moves both past the rest of the largest such
  // node: neither version changed an entry there, since a published node is
  // immutable and both versions hold it. False, and nothing moves, when
  // their leaves are different nodes. Reads no key.
  auto skip_shared(BlindBTreeIterator &o) -> bool {
    std::size_t shared = 0;
    while (shared < stack_.size() && shared < o.stack_.size()) {
      const auto &f = stack_[stack_.size() - 1 - shared];
      const auto &g = o.stack_[o.stack_.size() - 1 - shared];
      if (f.node != g.node || f.idx != g.idx)
        break;
      ++shared;
    }
    if (shared == 0)
      return false;
    leave(shared);
    o.leave(shared);
    return true;
  }
  // Same position; iterators over different versions never compare equal
  // unless both are at the end.
  auto operator==(const BlindBTreeIterator &o) const noexcept -> bool {
    if (stack_.empty() || o.stack_.empty())
      return stack_.empty() && o.stack_.empty();
    return stack_.back().node == o.stack_.back().node &&
           stack_.back().idx == o.stack_.back().idx;
  }

private:
  struct Frame {
    const N *node;
    std::uint32_t idx;
  };

  PersistentBlindBTree<LeafBytes> tree_; // pin; empty for a transient's
  const N *root_{nullptr};
  std::vector<Frame> stack_;

  enum class Seek { First, Last, End };

  BlindBTreeIterator(PersistentBlindBTree<LeafBytes> tree, const N *root,
                     Seek where)
      : tree_{std::move(tree)}, root_{root} {
    stack_.reserve(8);
    if (!root_ || where == Seek::End)
      return;
    if (where == Seek::First)
      descend_leftmost(root_);
    else
      descend_rightmost(root_);
  }

  // The first entry >= target: one read unless the leaf is empty.
  template <BlindKeyResolver R>
  BlindBTreeIterator(PersistentBlindBTree<LeafBytes> tree, const N *root,
                     Bytes target, R &res)
      : tree_{std::move(tree)}, root_{root} {
    stack_.reserve(8);
    const N *cur = root_;
    while (cur && !cur->is_leaf) {
      const auto idx = cur->child_index(target);
      stack_.push_back({cur, idx});
      cur = cur->child(idx);
    }
    // mcdc-exempt(C2): erase drops a leaf when it empties and validate()
    // rejects an empty one, so no version holds one. The test stays: past
    // an empty leaf, stepping back to count - 1 would wrap.
    if (!cur || cur->count == 0) {
      // An empty leaf is the end; inner frames left above it would not be.
      stack_.clear();
      return;
    }
    const auto p = L::position(cur, target, blind_detail::fingerprint(target),
                               res);
    stack_.push_back({cur, p.idx});
    if (p.idx == cur->count) {
      stack_.back().idx = cur->count - 1;
      advance();
    }
  }

  void descend_leftmost(const N *n) {
    while (!n->is_leaf) {
      stack_.push_back({n, 0});
      n = n->child(0);
    }
    stack_.push_back({n, 0});
  }
  void descend_rightmost(const N *n) {
    while (!n->is_leaf) {
      stack_.push_back({n, n->count});
      n = n->child(n->count);
    }
    stack_.push_back({n, static_cast<std::uint32_t>(n->count - 1)});
  }

  void advance() {
    if (stack_.empty())
      return;
    if (++stack_.back().idx < stack_.back().node->count)
      return;
    leave(1);
  }

  // Drops the lowest `frames` frames, and stops at the first entry after
  // the topmost of their nodes.
  void leave(std::size_t frames) {
    stack_.resize(stack_.size() - frames);
    while (!stack_.empty()) {
      auto &f = stack_.back();
      if (f.idx < f.node->count) {
        ++f.idx;
        descend_leftmost(f.node->child(f.idx));
        return;
      }
      stack_.pop_back();
    }
  }

  void retreat() {
    if (stack_.empty()) {
      if (root_)
        descend_rightmost(root_);
      return;
    }
    if (stack_.back().idx > 0) {
      --stack_.back().idx;
      return;
    }
    stack_.pop_back();
    while (!stack_.empty()) {
      auto &f = stack_.back();
      if (f.idx > 0) {
        --f.idx;
        descend_rightmost(f.node->child(f.idx));
        return;
      }
      stack_.pop_back();
    }
  }

  friend class PersistentBlindBTree<LeafBytes>;
  friend class TransientBlindBTree<LeafBytes>;
};

// ---------------------------------------------------------------------------
// PersistentBlindBTree<LeafBytes> — a handle to one immutable version: a
// root pointer, a size and a pin. Copying one pins the version; writes go
// through transient(). Every operation that needs a key's bytes takes the
// resolver as an argument; the tree never stores one.
// ---------------------------------------------------------------------------
export template <std::size_t LeafBytes> class PersistentBlindBTree {
  using N = blind_detail::N;
  using L = blind_detail::Leaf<LeafBytes>;
  using Bytes = blind_detail::Bytes;
  using Chain = VersionChain<btree_detail::ChainTraits<BlindRef>>;

public:
  static constexpr std::size_t kLeafEntries = L::kCap;

  PersistentBlindBTree() = default;
  PersistentBlindBTree(const PersistentBlindBTree &other)
      : root_{other.root_}, size_{other.size_}, version_{other.version_} {
    if (version_)
      chain().pin(version_);
  }
  auto operator=(const PersistentBlindBTree &other) -> PersistentBlindBTree & {
    if (this == &other)
      return *this;
    if (other.version_)
      chain().pin(other.version_);
    release();
    root_ = other.root_;
    size_ = other.size_;
    version_ = other.version_;
    return *this;
  }
  PersistentBlindBTree(PersistentBlindBTree &&other) noexcept
      : root_{std::exchange(other.root_, nullptr)},
        size_{std::exchange(other.size_, 0)},
        version_{std::exchange(other.version_, 0)} {}
  auto operator=(PersistentBlindBTree &&other) noexcept
      -> PersistentBlindBTree & {
    if (this == &other)
      return *this;
    release();
    root_ = std::exchange(other.root_, nullptr);
    size_ = std::exchange(other.size_, 0);
    version_ = std::exchange(other.version_, 0);
    return *this;
  }
  ~PersistentBlindBTree() { release(); }

  [[nodiscard]] auto size() const noexcept -> std::size_t { return size_; }
  [[nodiscard]] auto empty() const noexcept -> bool { return size_ == 0; }

  // A present key costs one read; an absent key almost never reads.
  template <BlindKeyResolver R>
  [[nodiscard]] auto get(Bytes key, R &res) const -> std::optional<BlindRef> {
    return blind_detail::find_ref<LeafBytes>(root_, key, res);
  }

  // Where `key` goes in this version (PreparedPath). With `place`, also
  // where an absent key would go in its leaf, which costs the read that
  // placing it costs: the leaf's candidate record.
  template <BlindKeyResolver R>
  void prepare_path(Bytes key, R &res, bool place, PreparedPath &p) const {
    p = {};
    const N *cur = root_;
    if (!cur)
      return;
    // A child index is below a node's byte size.
    static_assert(kBTreeNodeBytes <=
                  std::numeric_limits<std::uint16_t>::max());
    while (!cur->is_leaf) {
      if (p.depth == PreparedPath::kMaxDepth) {
        p = {};
        return;
      }
      const auto i = cur->child_index(key);
      p.idx[p.depth++] = static_cast<std::uint16_t>(i);
      cur = cur->child(i);
    }
    p.leaf = node_address(cur);
    p.leaf_tag = cur->tag;
    if (!place)
      return;
    p.pos = L::position(cur, key, blind_detail::fingerprint(key), res);
    if (p.pos->exact)
      p.found = L::ref_at(cur, p.pos->idx);
  }
  template <BlindKeyResolver R>
  [[nodiscard]] auto contains(Bytes key, R &res) const -> bool {
    return get(key, res).has_value();
  }
  // Whether key's entry points at `ref`, a record of key: true only if key
  // maps to that very record. Reads nothing.
  [[nodiscard]] auto holds(Bytes key, BlindRef ref) const -> bool {
    return blind_detail::holds_ref<LeafBytes>(root_, key, ref);
  }

  template <BlindKeyResolver R>
  [[nodiscard]] auto set(Bytes key, BlindRef ref, R &res) const
      -> PersistentBlindBTree;
  template <BlindKeyResolver R>
  [[nodiscard]] auto erase(Bytes key, R &res) const -> PersistentBlindBTree;
  [[nodiscard]] auto transient() const -> TransientBlindBTree<LeafBytes>;

  [[nodiscard]] auto begin() const -> BlindBTreeIterator<LeafBytes> {
    return {*this, root_, BlindBTreeIterator<LeafBytes>::Seek::First};
  }
  [[nodiscard]] auto end() const noexcept -> std::default_sentinel_t {
    return {};
  }
  [[nodiscard]] auto last() const -> BlindBTreeIterator<LeafBytes> {
    return {*this, root_, BlindBTreeIterator<LeafBytes>::Seek::Last};
  }
  // Past the last entry; -- from here is the last entry.
  [[nodiscard]] auto end_iter() const -> BlindBTreeIterator<LeafBytes> {
    return {*this, root_, BlindBTreeIterator<LeafBytes>::Seek::End};
  }
  template <BlindKeyResolver R>
  [[nodiscard]] auto lower_bound(Bytes key, R &res) const
      -> BlindBTreeIterator<LeafBytes> {
    return {*this, root_, key, res};
  }

  // -- Test and debug support --------------------------------------------

  [[nodiscard]] static auto parked_nodes() -> std::vector<const void *> {
    return chain().parked_nodes();
  }
  // Live versions and parked retired nodes, for stats().
  [[nodiscard]] static auto reclamation_gauges() { return chain().gauges(); }
  // Calls f(const void*) for every node reachable from this version.
  template <typename F> void visit_nodes(F &&f) const {
    std::vector<const N *> stack;
    if (root_)
      stack.push_back(root_);
    while (!stack.empty()) {
      const auto *n = stack.back();
      stack.pop_back();
      f(static_cast<const void *>(n));
      n->for_each_child([&](N *c) { stack.push_back(c); });
    }
  }

  // Shape statistics. used_bytes counts a leaf as its header plus its
  // entries, so used/capacity is the leaf fill.
  [[nodiscard]] auto stats() const -> BTreeStats {
    BTreeStats st;
    std::vector<std::pair<const N *, std::size_t>> stack;
    if (root_)
      stack.emplace_back(root_, 1);
    while (!stack.empty()) {
      const auto [n, depth] = stack.back();
      stack.pop_back();
      ++st.nodes;
      st.capacity_bytes += n->capacity;
      st.height = std::max(st.height, depth);
      if (n->is_leaf) {
        ++st.leaves;
        st.entries += n->count;
        st.used_bytes += L::kMetaOff + 12 * std::size_t{n->count};
        st.leaf_counts.push_back(n->count);
        continue;
      }
      st.used_bytes += n->capacity - n->free_bytes();
      st.dead_bytes += n->dead_bytes;
      n->for_each_child([&](N *c) { stack.emplace_back(c, depth + 1); });
    }
    return st;
  }

  // Checks every structural invariant, reading every key through `res`:
  // order, the crit bit and fingerprint of every entry, the separators'
  // bounds, leaf depth and the size. Throws std::logic_error on the first
  // violation. Returns the height (0 for an empty tree).
  template <BlindKeyResolver R> auto validate(R &res) const -> std::size_t {
    if (!root_)
      return 0;
    std::size_t leaf_depth = 0;
    std::size_t keys = 0;
    validate_node(root_, 1, nullptr, nullptr, res, leaf_depth, keys);
    if (keys != size_)
      throw std::logic_error{"blind btree: size does not match key count"};
    return leaf_depth;
  }

public:
  // The version this tree is: two trees with one version are one tree.
  [[nodiscard]] auto version() const noexcept -> std::uint64_t {
    return version_;
  }
  // Whether a tree derived from this one is still alive, so this one
  // cannot be derived from again. The empty tree (version 0) can always be.
  [[nodiscard]] auto has_successor() const -> bool {
    return version_ != 0 && chain().has_successor(version_);
  }

private:
  N *root_{nullptr};
  std::size_t size_{0};
  std::uint64_t version_{0};

  PersistentBlindBTree(N *root, std::size_t size, std::uint64_t version) noexcept
      : root_{root}, size_{size}, version_{version} {}

  static auto chain() -> Chain & { return Chain::instance(); }

  void release() noexcept {
    if (version_)
      chain().unpin(version_, root_);
    root_ = nullptr;
    size_ = 0;
    version_ = 0;
  }

  template <BlindKeyResolver R>
  static void validate_node(const N *n, std::size_t depth,
                            const std::vector<std::byte> *lo,
                            const std::vector<std::byte> *hi, R &res,
                            std::size_t &leaf_depth, std::size_t &keys) {
    auto fail = [] [[noreturn]] (const char *what) {
      throw std::logic_error{std::string{"blind btree: "} + what};
    };
    auto in_bounds = [&](Bytes k) {
      if (lo && btree_detail::compare_bytes(k, Bytes{*lo}) < 0)
        fail("key below lower bound");
      if (hi && btree_detail::compare_bytes(k, Bytes{*hi}) >= 0)
        fail("key at or above upper bound");
    };
    if (n->is_leaf) {
      if (n->count == 0 || n->count > L::kCap)
        fail("leaf count out of range");
      std::vector<std::byte> prev;
      for (std::uint32_t i = 0; i < n->count; ++i) {
        const Bytes k = res.key_at(L::ref_at(n, i));
        in_bounds(k);
        if (L::fp_at(n, i) != blind_detail::fingerprint(k))
          fail("fingerprint does not match key");
        if (i > 0) {
          if (btree_detail::compare_bytes(k, Bytes{prev}) <= 0)
            fail("entries out of order");
          if (L::crit_at(n, i) != blind_detail::crit(Bytes{prev}, k))
            fail("crit bit does not match neighbours");
        }
        prev.assign(k.begin(), k.end());
      }
      std::uint8_t expected[L::kIndexSlots];
      L::compute_index(n, expected);
      if (std::memcmp(expected, L::top(n), L::kIndexSlots) != 0)
        fail("leaf index does not match its crit bits");
      if (leaf_depth == 0)
        leaf_depth = depth;
      else if (leaf_depth != depth)
        fail("leaves at different depths");
      keys += n->count;
      return;
    }
    if (n->first_child == nullptr)
      fail("inner node without children");
    if (n->free_bytes() > n->capacity)
      fail("free bytes overflow");
    std::vector<std::vector<std::byte>> seps(n->count);
    for (std::uint32_t i = 0; i < n->count; ++i) {
      const auto k = n->key(i);
      seps[i].resize(k.size());
      k.copy_tail(0, seps[i].data());
      in_bounds(Bytes{seps[i]});
      if (N::slot_head(n->slots()[i]) != btree_detail::head_of(n->suffix(i)))
        fail("head does not match separator");
      if (i > 0 &&
          btree_detail::compare_bytes(Bytes{seps[i]}, Bytes{seps[i - 1]}) <= 0)
        fail("separators out of order");
    }
    for (std::uint32_t c = 0; c <= n->count; ++c)
      validate_node(n->child(c), depth + 1, c > 0 ? &seps[c - 1] : lo,
                    c < n->count ? &seps[c] : hi, res, leaf_depth, keys);
  }

  friend class TransientBlindBTree<LeafBytes>;
  friend class BlindBTreeIterator<LeafBytes>;
  friend class BlindBulkLoader<LeafBytes>;
};

// ---------------------------------------------------------------------------
// TransientBlindBTree<LeafBytes> — a mutable working copy of one version:
// it edits the nodes it created in place and copies the rest. Single-owner,
// move-only; persistent() publishes and consumes it. Every write reads one key (the candidate's), plus one
// more when a leaf splits and the right half starts with an existing key.
// ---------------------------------------------------------------------------
export template <std::size_t LeafBytes> class TransientBlindBTree {
  using N = blind_detail::N;
  using Bytes = blind_detail::Bytes;

public:
  TransientBlindBTree(const TransientBlindBTree &) = delete;
  auto operator=(const TransientBlindBTree &) -> TransientBlindBTree & = delete;
  TransientBlindBTree(TransientBlindBTree &&other) noexcept
      : base_{std::move(other.base_)}, session_{std::move(other.session_)},
        root_{std::exchange(other.root_, nullptr)},
        size_{std::exchange(other.size_, 0)},
        changed_{std::exchange(other.changed_, false)},
        writes_{std::exchange(other.writes_, 0)},
        path_stats_{std::exchange(other.path_stats_, {})} {}
  auto operator=(TransientBlindBTree &&other) noexcept -> TransientBlindBTree & {
    if (this != &other) {
      discard();
      base_ = std::move(other.base_);
      session_ = std::move(other.session_);
      root_ = std::exchange(other.root_, nullptr);
      size_ = std::exchange(other.size_, 0);
      changed_ = std::exchange(other.changed_, false);
      writes_ = std::exchange(other.writes_, 0);
      path_stats_ = std::exchange(other.path_stats_, {});
    }
    return *this;
  }
  ~TransientBlindBTree() { discard(); }

  [[nodiscard]] auto size() const noexcept -> std::size_t { return size_; }

  template <BlindKeyResolver R>
  [[nodiscard]] auto get(Bytes key, R &res) const -> std::optional<BlindRef> {
    ensure_active();
    return blind_detail::find_ref<LeafBytes>(root_, key, res);
  }

  template <BlindKeyResolver R> void set(Bytes key, BlindRef ref, R &res) {
    auto always = [](const BlindRef &, const BlindRef &) { return true; };
    (void)upsert(key, ref, res, always);
  }

  // Operations on a key by one of its records, read-free: `from` (`ref`)
  // must be a record of `key`, current or earlier. A record location names
  // one record, which holds one key, so an entry pointing at it is key's.
  // Each does nothing and returns false unless key's entry points at it.
  [[nodiscard]] auto holds(Bytes key, BlindRef ref) const -> bool {
    ensure_active();
    return blind_detail::holds_ref<LeafBytes>(root_, key, ref);
  }
  auto replace_at(Bytes key, BlindRef from, BlindRef to) -> bool {
    ensure_active();
    blind_detail::check_ref(key, to);
    ++writes_;
    const auto r = session_.replace_at(root_, key, from, to);
    if (!r.changed)
      return false;
    changed_ = true;
    (void)session_.take_displaced();
    return true;
  }
  auto erase_at(Bytes key, BlindRef from) -> bool {
    ensure_active();
    ++writes_;
    const auto r = session_.erase_at(root_, key, from);
    if (!r.changed)
      return false;
    changed_ = true;
    --size_;
    return true;
  }

  // Inserts if absent, replaces if should_replace(existing, incoming).
  // Returns the displaced reference.
  template <BlindKeyResolver R, typename Pred>
  auto upsert(Bytes key, BlindRef ref, R &res, Pred &&should_replace)
      -> std::optional<BlindRef> {
    ensure_active();
    blind_detail::check_ref(key, ref);
    ++writes_;
    const auto r = session_.upsert(root_, key, ref, res, should_replace);
    if (!r.changed)
      return std::nullopt;
    changed_ = true;
    if (r.inserted)
      ++size_;
    return session_.take_displaced();
  }

  // Returns the erased reference.
  template <BlindKeyResolver R>
  auto erase(Bytes key, R &res) -> std::optional<BlindRef> {
    ensure_active();
    ++writes_;
    const auto r = session_.erase(root_, key, res);
    if (!r.changed)
      return std::nullopt;
    changed_ = true;
    --size_;
    return session_.take_displaced();
  }

  // The writes above, given the key's PreparedPath from an earlier version
  // and the plan's PathFollow. Each goes down the path where route() says
  // it still leads to the key's leaf, and by key otherwise; either way it
  // decides exactly what the write by key decides, since only the route to
  // the leaf differs. Counted in path_stats().
  enum class Route : std::uint8_t {
    kKey,       // the path no longer leads to the key's leaf
    kSame,      // to the leaf it was prepared in, unchanged since
    kFollowed,  // to the copy of it the plan's last write made, just now
  };
  // A leaf's key range never narrows while it is in the tree: only its own
  // split narrows it, and a split replaces the leaf. Whatever was removed or
  // split around it, a walk that reaches the path's leaf (its address and
  // tag, see PreparedPath) reaches the leaf that holds the key, and that
  // leaf is as the path saw it: a write changes only the nodes its own
  // session made, and that leaf's session has ended. f.now holds the range
  // of the leaf it was copied from: one write changed it without splitting
  // it, and no write since (f.write) can have split it or freed it.
  //
  // This holds only when the tree is a descendant of the version the path
  // was prepared in: a version from before it can hold the same leaf with a
  // narrower range. The caller ensures that (DB::head_generation_).
  [[nodiscard]] auto route(const PreparedPath &p, const PathFollow &f) const
      noexcept -> Route {
    if (p.leaf == 0)
      return Route::kKey;
    const N *cur = root_;
    if (!cur)
      return Route::kKey;
    for (std::uint8_t d = 0; d < p.depth; ++d) {
      // The tree may have lost levels, or entries of this node, since.
      if (cur->is_leaf)
        return Route::kKey;
      if (p.idx[d] > cur->count)
        return Route::kKey;
      cur = cur->child(p.idx[d]);
    }
    if (!cur->is_leaf)
      return Route::kKey;
    const auto at = node_address(cur);
    if (at == p.leaf && cur->tag == p.leaf_tag)
      return Route::kSame;
    if (at == f.now && f.write == writes_)
      return Route::kFollowed;
    return Route::kKey;
  }
  auto replace_at(Bytes key, BlindRef from, BlindRef to,
                  const PreparedPath &p, PathFollow &f) -> bool {
    if (!on_path(p, f))
      return replace_at(key, from, to);
    ensure_active();
    blind_detail::check_ref(key, to);
    ++writes_;
    const auto r = session_.replace_at(root_, key, from, to, p);
    follow(f);
    if (!r.changed)
      return false;
    changed_ = true;
    (void)session_.take_displaced();
    return true;
  }
  auto erase_at(Bytes key, BlindRef from, const PreparedPath &p, PathFollow &f)
      -> bool {
    if (!on_path(p, f))
      return erase_at(key, from);
    ensure_active();
    ++writes_;
    const auto r = session_.erase_at(root_, key, from, p);
    follow(f);
    if (!r.changed)
      return false;
    changed_ = true;
    --size_;
    return true;
  }
  template <BlindKeyResolver R, typename Pred>
  auto upsert(Bytes key, BlindRef ref, R &res, Pred &&should_replace,
              const PreparedPath &p, PathFollow &f) -> std::optional<BlindRef> {
    const auto route_now = route(p, f);
    count_route(route_now);
    if (route_now == Route::kKey)
      return upsert(key, ref, res, should_replace);
    ensure_active();
    blind_detail::check_ref(key, ref);
    ++writes_;
    const auto r = session_.upsert(root_, key, ref, res, should_replace, p,
                                   route_now == Route::kSame && p.pos.has_value());
    follow(f);
    if (!r.changed)
      return std::nullopt;
    changed_ = true;
    if (r.inserted)
      ++size_;
    return session_.take_displaced();
  }
  [[nodiscard]] auto path_stats() const noexcept -> PathStats {
    return path_stats_;
  }

  [[nodiscard]] auto persistent() && -> PersistentBlindBTree<LeafBytes> {
    ensure_active();
    if (!changed_) {
      session_.finish();
      root_ = nullptr;
      size_ = 0;
      return std::move(base_);
    }
    PersistentBlindBTree<LeafBytes>::chain().publish(
        session_.tag(), base_.version_, session_.retired_list());
    const auto version = session_.tag();
    session_.finish();
    auto live_size = std::exchange(size_, 0);
    auto *root = std::exchange(root_, nullptr);
    base_ = PersistentBlindBTree<LeafBytes>{};
    return PersistentBlindBTree<LeafBytes>{root, live_size, version};
  }

  // The iterator holds raw node pointers: do not mutate while it is alive.
  template <BlindKeyResolver R>
  [[nodiscard]] auto lower_bound(Bytes key, R &res) const
      -> BlindBTreeIterator<LeafBytes> {
    ensure_active();
    return {PersistentBlindBTree<LeafBytes>{}, root_, key, res};
  }

private:
  PersistentBlindBTree<LeafBytes> base_;
  blind_detail::BlindSession<LeafBytes> session_;
  N *root_{nullptr};
  std::size_t size_{0};
  bool changed_{false};
  std::uint64_t writes_{0};  // every write call, by path or by key (PathFollow)
  PathStats path_stats_;

  void count_route(Route r) noexcept {
    ++(r == Route::kKey ? path_stats_.missed : path_stats_.replayed);
  }
  auto on_path(const PreparedPath &p, const PathFollow &f) noexcept -> bool {
    const auto r = route(p, f);
    count_route(r);
    return r != Route::kKey;
  }
  // After a path write: the plan's next path may follow the leaf it left.
  void follow(PathFollow &f) const noexcept {
    const auto *now = session_.last_leaf();
    f = now ? PathFollow{node_address(now), writes_} : PathFollow{};
  }

  explicit TransientBlindBTree(const PersistentBlindBTree<LeafBytes> &base)
      : base_{base}, root_{base.root_}, size_{base.size_} {}

  void ensure_active() const {
    if (!session_.usable()) [[unlikely]]
      throw std::logic_error{
          "TransientBlindBTree already consumed, or a write to it failed"};
  }

  void discard() noexcept {
    session_.discard_all(root_);
    root_ = nullptr;
    size_ = 0;
  }

  friend class PersistentBlindBTree<LeafBytes>;
};

template <std::size_t LeafBytes>
auto PersistentBlindBTree<LeafBytes>::transient() const
    -> TransientBlindBTree<LeafBytes> {
  return TransientBlindBTree<LeafBytes>{*this};
}

template <std::size_t LeafBytes>
template <BlindKeyResolver R>
auto PersistentBlindBTree<LeafBytes>::set(Bytes key, BlindRef ref, R &res) const
    -> PersistentBlindBTree {
  auto t = transient();
  t.set(key, ref, res);
  return std::move(t).persistent();
}

template <std::size_t LeafBytes>
template <BlindKeyResolver R>
auto PersistentBlindBTree<LeafBytes>::erase(Bytes key, R &res) const
    -> PersistentBlindBTree {
  if (!root_)
    return *this;
  auto t = transient();
  if (!t.erase(key, res))
    return *this;
  return std::move(t).persistent();
}

// ---------------------------------------------------------------------------
// BlindBulkLoader<LeafBytes> — builds a tree from keys appended in strictly
// ascending order. Every key's bytes are in hand, so crit bits, fingerprints
// and separators come from the stream without a single read. Leaves are
// filled to capacity unless a fill is given; the levels above them are built
// by the base.
// ---------------------------------------------------------------------------
export template <std::size_t LeafBytes>
class BlindBulkLoader : private btree_detail::BulkLoader<BlindRef> {
  using Base = btree_detail::BulkLoader<BlindRef>;
  using N = blind_detail::N;
  using L = blind_detail::Leaf<LeafBytes>;
  using Bytes = blind_detail::Bytes;

public:
  BlindBulkLoader() = default;
  // Fills each leaf to `fill` of its capacity rather than to the brim. A full
  // leaf splits into two halves on the first insert after the load, so a
  // tree loaded full and then written at random spends a stretch near half
  // full; slack lets each leaf take a few inserts first.
  explicit BlindBulkLoader(double fill) : BlindBulkLoader{fill, fill} {}
  // Spreads the fill of successive leaves evenly over [fill_min, fill_max],
  // so they do not all reach capacity, and split, at the same time.
  BlindBulkLoader(double fill_min, double fill_max)
      : fill_min_{fill_min}, fill_max_{fill_max} {
    next_target();
  }
  BlindBulkLoader(const BlindBulkLoader &) = delete;
  auto operator=(const BlindBulkLoader &) -> BlindBulkLoader & = delete;
  ~BlindBulkLoader() {
    if (leaf_)
      N::destroy(leaf_);
  }

  // Throws std::invalid_argument if `key` does not sort after the previous.
  void append(Bytes key, BlindRef ref) {
    blind_detail::check_ref(key, ref);
    std::uint32_t crit_bit = 0;
    if (this->size_ > 0) {
      const auto c = blind_detail::crit(Bytes{prev_}, key);
      if (c == blind_detail::kNoCrit || blind_detail::bit(key, c) == 0)
        throw std::invalid_argument{"BlindBulkLoader: keys not ascending"};
      crit_bit = c;
    }
    if (leaf_ && leaf_->count >= leaf_target_) {
      seal_leaf();
      next_target();
    }
    if (!leaf_) {
      leaf_ = L::allocate(this->session_.tag());
      if (this->size_ > 0)
        sep_ = Base::separator(Bytes{prev_}, key);
      crit_bit = 0;
    }
    L::write(L::arrays(leaf_), leaf_->count, crit_bit,
             blind_detail::fingerprint(key), ref);
    ++leaf_->count;
    if (this->size_ == 0)
      first_.assign(key.begin(), key.end());
    ++this->size_;
    prev_.assign(key.begin(), key.end());
  }

  [[nodiscard]] auto size() const noexcept -> std::size_t { return this->size_; }

  [[nodiscard]] auto finish() && -> PersistentBlindBTree<LeafBytes> {
    seal_leaf();
    const auto tag = this->session_.tag();
    const auto size = this->size_;
    auto *root = std::move(*this).assemble_root(tag);
    if (!root)
      return {};
    return PersistentBlindBTree<LeafBytes>{root, size, tag};
  }

  // Seals the leaves without building the tree above them, so loaders that
  // ran in parallel over disjoint, ascending slices can be joined by
  // concat().
  [[nodiscard]] auto seal() && -> btree_detail::LeafRun<BlindRef> {
    seal_leaf();
    return std::move(*this).take_run(std::move(first_), std::move(prev_));
  }

  // The runs' keys must ascend from run to run.
  [[nodiscard]] static auto concat(
      std::vector<btree_detail::LeafRun<BlindRef>> runs)
      -> PersistentBlindBTree<LeafBytes> {
    BlindBulkLoader out;
    const auto tag = Base::concat_into(out, runs);
    const auto size = out.size_;
    auto *root = std::move(out).assemble_root(tag);
    if (!root)
      return {};
    return PersistentBlindBTree<LeafBytes>{root, size, tag};
  }

private:
  double fill_min_{1.0};
  double fill_max_{1.0};
  double spread_{0.0}; // position in [0, 1), advanced by the golden ratio
  std::size_t leaf_target_{L::kCap};

  void next_target() {
    const auto fill = fill_min_ + (fill_max_ - fill_min_) * spread_;
    spread_ += 0.6180339887498949;
    spread_ -= static_cast<double>(static_cast<std::size_t>(spread_));
    leaf_target_ = std::clamp<std::size_t>(
        static_cast<std::size_t>(static_cast<double>(L::kCap) * fill), 1,
        L::kCap);
  }
  N *leaf_{nullptr};
  std::vector<std::byte> first_; // the first key appended
  std::vector<std::byte> prev_;  // the last key appended
  std::vector<std::byte> sep_;  // separator before the leaf being filled

  void seal_leaf() {
    if (!leaf_)
      return;
    L::build_index(leaf_);
    this->reserve_children(0, 1);
    this->adopt_child(0, leaf_, std::move(sep_));
    leaf_ = nullptr;
    sep_.clear();
  }
};

} // namespace bytecask
