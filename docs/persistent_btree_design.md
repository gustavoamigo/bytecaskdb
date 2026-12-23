# Persistent B+ tree key directory — design

Status: **implemented; the engine's default key directory from 2026-09-18
until the blind-leaf variant replaced it** (`docs/blind_leaf_btree_design.md`,
2026-09-24). The inner nodes, path copying, `BuildSession` and reclamation
below are what the blind tree builds on, in `bytecaskdb/btree_core.cppm`.
The keyed leaves, the tree over them and its recovery have been removed;
[`62832d9`](https://github.com/gustavoamigo/bytecaskdb/tree/62832d9ab1f3992e994699493f6796282b23880b)
is the last commit that has them. References to them below, and to
`bytecaskdb/btree.cppm`, describe the tree as it was. See
[Implementation notes](#implementation-notes-first-version) for what was
built, what differs from the design below, and what was measured.
Date: 2026-09-17 (design), 2026-09-17 (first version), 2026-09-18 (made default)
The radix tree stayed selectable with `BYTECASK_KEYDIR=radix` for a while
and has since been removed; `docs/persistent_radix_tree_design.md` is kept
as its record. Its reclaimer lives on as `bytecaskdb/version_chain.cppm`
(`docs/radix_tree_epoch_reclamation_design.md`). References to the radix
tree below describe it as it was.
Baseline for every code reference: `main` at `5297632`, and
`radix-epoch-reclamation` at `9023a58` for the reclaimer.

## Problem

The key directory is a persistent adaptive radix tree. It works and it is
well tested, but it has grown to the point where its complexity is the cost:

- `bytecaskdb/radix_tree.cppm` is 2,854 lines on `main` and 3,245 on the
  #86 branch. Five node shapes (`Node`, `Node4`, `Node16`, `Node48`,
  `Node256`), each with its own `find_child`, `child_at`, `next_child`,
  `insert_child`, `remove_child` and `clone` arm, promotion on the 5th,
  17th and 49th child and demotion with 75% hysteresis so a node near a
  boundary does not thrash.
- Prefixes are capped at 7 inline bytes, so a long key is a chain of
  routing nodes; `build_leaf_chain` and `build_routing_chain` exist to cut
  and re-cut those chains, and erase has to compress them back
  (`merge_with_child`). Iteration and `lower_bound` have to handle a key
  spread over a path of nodes, which is why `seek` is 80 lines per iterator.
- The ordinal walk on `Node256` was quadratic until a review found it;
  the fix was another cursor abstraction (`ChildCursor`, `next_child`).
- Every one of the four algorithms (`set`, `upsert`, `erase`, `merge`)
  exists twice, once persistent and once transient, and #86 moves them
  into a `BuildSession` to get the garbage sites down to one.

Each piece is justified on its own. Together they are hard to hold in one
head, and every change to reclamation, iteration or memory layout has to
be made five times.

A B+ tree has one node shape. Keys live in leaves; inner nodes hold
separators. Path copying copies a handful of nodes per write, at any key
length. This document designs that replacement with the same three
properties the radix tree has today: a persistent structure through path
copying and structural sharing, a transient that edits in place, and
epoch-based reclamation without reference counts. It states where the
B+ tree is expected to be better, where it is expected to be worse, and
how the difference is measured before the radix tree is removed.

## Learnings taken from #86

The reclamation work in #86 and its review settled several things this
design keeps rather than re-derives:

1. **Per-child reference counts are the write-path cost.** Cloning or
   releasing a node touched every child's counter, cache misses on a large
   tree. A B+ tree inner node has 50 to 150 children, so counting would be
   worse here than it was for the radix tree. Nodes carry no count.
2. **Per-epoch reclamation stalls on a long snapshot.** Freeing a retired
   list once no older version is alive lets one `db.snapshot()` pin
   everything retired after it, so memory grows with the write rate. The
   structural-sharing memory test caught it at 378 KB against 220 KB. The
   free rule is per node: a node created by version `S` and retired by
   version `R` is reachable from a live version `V` exactly when
   `S <= V < R`.
3. **Versions form a chain, and that has to be enforced.** The interval
   rule is exact only when every version above `R` derives from `R`. Two
   siblings from one base freed nodes the other still read (ASAN found it
   after the review's probe). `publish` throws on a base that already has a
   successor; `DB::resume` resets the head before deriving; a dead head
   without a successor is *retracted*, not spliced out.
4. **Publishing must allocate nothing.** The first registry (`std::map` of
   records, `std::set` of tags) made the one-version-per-key path 87%
   slower at 1k keys. Flat vectors, a handful of live versions, retired
   nodes kept in the vector the session built.
5. **Lock traffic on pin and unpin is visible.** Four percent of the
   no-sync put went to the registry mutex (#85). The B+ tree reduces the
   number of publishes (one per batch, unchanged) but not the number of
   handle copies; #85 stays a follow-up on the shared reclaimer.
6. **The node layer knows nothing about lifetime.** Node methods return
   displaced allocations; one `discard()` site in the session decides
   free-now versus retire.
7. **Iterators hold a handle** (one pin) and raw node pointers.
8. **`merge` consumes its inputs** and starts a new lineage; the engine's
   error paths take `EngineState::degraded_copy` rather than deriving a
   version; a transient nothing was written to hands back its base.
9. **A test-only accounting invariant** (`allocated - freed - parked ==
   reachable`) is what finds missed garbage sites, together with ASAN with
   leak detection over the whole suite.

`VersionChain` on the #86 branch (`radix_tree.cppm:1132-1500`) implements
2, 3, 4, 6 and 8 and depends on the tree only through a node's tag, a
subtree walk and a destroy function. This design reuses it as its own
module (`bytecask.version_chain`) with those three operations supplied by
the B+ tree node. The reclaimer is not redesigned here; what changes is
how little garbage a B+ tree write produces and how few sites produce it.

## What the engine needs from the tree

The engine and `u32_map.cppm` use this surface, and the replacement keeps
it name-for-name so the switch is a type alias:

| Used by | Operations |
|---|---|
| `DB::get`, `contains_key`, `Snapshot` | `get`, `get_ptr`, `contains` |
| `TransientEngineState::apply_*` | transient `get`, `set`, `erase`, `upsert`, `lower_bound` (range delete and range guards collect keys first, then erase: `bytecask.cppm:1727-1743`) |
| `iter_from`, `keys_from`, `riter_from`, `rkeys_from` | `begin`, `lower_bound`, `upper_bound`, `rbegin().base()`, `value_begin`, `value_lower_bound`, `value_rbegin`, `value_rlower_bound`; iterators yield `(span<const byte> key, const V&)` with the span valid until the next advance; `operator--` on the forward iterator |
| Recovery | `merge(a, b, resolve)`, persistent `erase` for tombstones, `size` |
| `PersistentU32Map<V>` (since removed: *Next steps*, item 4) | `get_ptr`, `set`, `erase`, `begin`, with `V = FileStats` and `V = std::shared_ptr<DataFile>` |
| Everything | `transient()`, `persistent() &&`, copy of a handle is an O(1) snapshot |

Two constraints follow from the value types. `KeyDirEntry` is 16 bytes and
trivially copyable. `std::shared_ptr<DataFile>` is not: the tree must
construct and destroy `V` properly, so a node clone is a loop over live
entries, not one `memcpy`. The layout below stores `V` at an aligned
address inside the node and never moves it in place, so `const V*` and
`const V&` returned to callers stay valid for as long as the node does,
which is as long as the caller's handle.

Keys are byte strings up to `Options::max_key_bytes` (default 4,096, hard
ceiling 65,535 from the u16 wire field). The layout has to admit a key of
65,535 bytes without a second storage mechanism.

## Decisions

| # | Decision | Choice | Why |
|---|---|---|---|
| D1 | Variant | B+ tree: values only in leaves, inner nodes hold suffix-truncated separators, **no sibling links** | Sibling links break structural sharing (updating a leaf would touch its neighbour). Iteration keeps a stack of `(node, index)` like today. |
| D2 | Node shape | One slotted node: 32-byte header, node prefix, `u64` slot array growing up, entry heap growing down. A leaf entry is `V + key suffix`; an inner entry is `Node* + separator suffix`. `is_leaf` picks the payload size, nothing else differs. | One layout means one search, one insert, one erase, one pack, one clone. |
| D3 | Node size | `kBTreeNodeBytes = 1024` for every node, leaf or inner, compile-time, read from the per-node `capacity` field. A node is larger only when a single key needs it, and such a node holds exactly one entry. | First 4 KiB, for read depth. Measured later on the blind tree (§Node size, revisited): a commit of random keys copies one parent per leaf it changes, so the inner size set the write path's copy volume; 1 KiB took 11–12% off the serial section and gained 3–5% on HammerDB, for one to two more levels and 10–15% on random-key point reads. |
| D4 | Node prefix | Every key in a node shares `prefix_len` bytes, stored once. Recomputed on split and rebuild from the first and last key. | What keeps structured keys dense (§Memory) and makes heads discriminating. |
| D5 | In-node search | 4-byte key heads in the high half of each `u64` slot; lower bound = count of slots below `head << 32`, a branch-free loop clang vectorises; ties resolved by full compare. | Avoids touching the heap for most keys and avoids branch mispredicts. No intrinsics unless `-Rpass=loop-vectorize` shows the loop is scalar. |
| D6 | Deletion | Lazy: no rebalancing. An emptied node is unlinked and freed; the root collapses when it has one child. | A B+ tree stays correct at any fill. Sibling merge is a follow-up gated by the churn memory tests. |
| D7 | Reclamation | `VersionChain` from #86, lifted into its own module: chain contract, per-node interval rule, retraction, allocation-free publish. Version tag stamped in the node header at creation. | Reviewed, ASAN/TSAN clean, shape-agnostic. |
| D8 | Transient | One `BuildSession` per transient: a node is owned iff `tag == session tag`; owned nodes are edited, rebuilt or split in place and freed when the write that replaced them has moved the root; foreign nodes are cloned and retired. Discard without publish frees created nodes. | Same rules as #86 with fewer sites (§Garbage). |
| D9 | Recovery merge | Consuming `merge(a, b, resolve)` as a two-way ordered merge into a fresh lineage with an append builder, for API parity. A range-parallel k-way merge follows if the recovery gate fails. | Subtree reuse across trees is what made the radix merge complex; sequential rebuild is O(n) with a hot working set. |
| D10 | Iterators | Stack of `(const Node*, index)` sized to the tree height, a handle pin, a key buffer rebuilt on advance (prefix + suffix). Value iterators skip the buffer. | Same contract as today: a span valid until the next advance, no dangling. |
| D11 | Persistent one-shot `set`/`erase` | `transient().set().persistent()` | One code path; tests and `u32_map` use these. |
| D12 | Portability | `Node*` is 4 bytes on wasm32 and the layout adapts through `sizeof`/`alignof`; slots are `u64` words built with shifts, so the search does not depend on endianness. `BYTECASK_SINGLE_THREADED` is unchanged. | The WASM backend builds this module too. |

## Node layout

```
                     capacity bytes (kNodeBytes, or exactly what one giant key needs)
  ┌──────────────┬─────────────┬────────────────────────┬──── free ────┬──────────────────────┐
  │ header 32 B  │ prefix      │ slots: count × u64  →  │              │ ←  entries (heap)    │
  └──────────────┴─────────────┴────────────────────────┴──────────────┴──────────────────────┘
                 ^ 32          ^ align8(32 + prefix_len)                ^ end - heap_floor   ^ end

  slot   = head << 32 | len << 16 | off          head: first 4 suffix bytes, big-endian, zero-padded
                                                  len:  suffix length
                                                  off:  distance from the node end to the entry end
  entry  = [payload][key suffix]                  payload: V (leaf) or Node* (inner)
           entry start is aligned to alignof(payload); entry size rounds up to that alignment
```

```cpp
struct NodeHeader {                 // 32 bytes
  std::uint64_t tag;                // version that created the node; ownership test in a
                                    // transient, window start for reclamation
  Node *first_child;                // inner only: child left of every separator
  std::uint32_t capacity;           // bytes allocated
  std::uint16_t count;              // entries: keys in a leaf, separators in an inner node
  std::uint16_t prefix_len;         // bytes every key in this node shares; stored once
  std::uint16_t heap_floor;         // distance from the node end to the lowest live entry
  std::uint16_t dead_bytes;         // bytes of erased or replaced entries; reclaimed by pack()
  std::uint8_t is_leaf;
};
```

Invariants, checked by a debug `validate()` and by the tests:

- Slots are sorted by full key (prefix + suffix). Heads are consistent with
  the suffix bytes.
- `prefix_len` is at most the common prefix of the first and last key.
  It may be shorter; it is only ever extended by `pack()`.
- An inner node with `count` separators has `count + 1` children:
  `first_child`, then the payload of each entry. The subtree at child `i`
  holds keys in `[sep_i, sep_{i+1})`, with `sep_0 = -inf`.
- A leaf holds at least one key; an inner node at least one separator,
  except the root, which may be an empty leaf. A single-child inner node
  can exist below the root after deletions; it costs one hop and is
  unwound when its last child goes. All leaves are at the same depth.
- `capacity > kNodeBytes` implies `count == 1`. Such a node has no slack,
  so the next insert into it splits. This is why `off` is measured from
  the node end to the entry *end*: a 65,535-byte key's entry starts more
  than 65,535 bytes from the node end, but ends at it.
- Nodes are immutable once their version is published. A node is written
  only by the session whose tag it carries.

Sizes for `V = KeyDirEntry` (16 B) on a 64-bit host: an entry is
`align8(16 + suffix)`, a slot 8 B. A 1 KiB leaf holds about 15 keys of
36 bytes, about 45 of 8 bytes (at 4 KiB, before §Node size, revisited:
about 60 and 100). An inner entry is `align8(8 + separator)`; separators
are short (§Split), so inner fanout is about 27 to 38 (100 to 150 at 4 KiB).

### Search within a node

`head` is the first four suffix bytes as a big-endian integer, zero-padded
for shorter suffixes. For two suffixes `a` and `b`, `head(a) < head(b)`
implies `a < b`, and `head(a) > head(b)` implies `a > b`; equal heads decide
nothing. So the lower bound of a target in a node is:

```cpp
// Under the node prefix has already been matched.
auto lower_bound_in(const Node &n, std::span<const std::byte> suffix) -> Position {
  const auto target = std::uint64_t{head_of(suffix)} << 32;
  std::size_t pos = 0;
  for (std::size_t i = 0; i < n.count; ++i)     // branch-free; vectorised by clang
    pos += n.slots[i] < target;
  for (; pos < n.count && head(n.slots[pos]) == head_of(suffix); ++pos) {
    const auto cmp = compare(n.suffix_at(pos), suffix);
    if (cmp >= 0) return {pos, cmp == 0};
  }
  return {pos, false};
}
```

The first loop reads 8 bytes per key from one contiguous array: 480 bytes
for a 60-key leaf. Clang vectorises `pos += slot < target` at `-O3` with
`-march=native` (AVX2: four slots per compare; NEON and WASM SIMD128: two).
The tie loop touches the heap only for keys whose first four suffix bytes
equal the target's, which under a node prefix is the target itself and its
immediate neighbours. This is the Umbra/LeanStore "heads" technique with
the head packed into the slot word so no gather is needed.

The implementation ships the scalar loop and a build check that it was
vectorised. Explicit intrinsics are out of scope until a profile shows the
loop as a cost.

Routing in an inner node uses the same function: with `(pos, exact)` for
the key, the child index is `pos + 1` if `exact` else `pos`.

### Comparing against the node prefix

A lookup descends with `remaining = key`. At each node it compares
`remaining[0..prefix_len)` with the stored prefix. If they match, it
searches the node with `remaining.subspan(prefix_len)`. If they differ at
byte `i`, every key in the node is on one side of the target: for a
lookup that is "absent"; for `lower_bound` the position is `0` or `count`
by the sign of the first differing byte; for an inner node the child is
`first_child` or the last child. This is the same three-way case the
radix tree's `seek` has, once per node instead of once per prefix chunk.

## Algorithms

Every algorithm is written once, inside `BuildSession`, and every
persistent operation is a one-node session (D11). The descriptions below
are for a transient; the persistent variant is the same code with
`persistent()` at the end.

### get

Descend from the root: prefix check, `lower_bound_in`, child. At the leaf,
`exact` decides. No allocation, no atomics; the caller's handle keeps the
nodes alive.

### set (insert or overwrite)

1. Descend, recording the path `(node, child index)`.
2. Make the leaf mutable: `mutable_copy(leaf)` returns `leaf` itself if the
   session owns it, otherwise a clone with the session's tag, and retires
   the source. Then the same for each ancestor whose child pointer has to
   change, bottom-up. In a transient that touches the same leaf again the
   whole path is owned and nothing is copied.
3. Overwrite: if `exact`, replace the payload in place (destroy the old
   `V`, construct the new one at the same address). The key bytes do not
   change. Size unchanged.
4. Insert: if the key does not share the node prefix, `rebuild` with the
   shorter prefix (§Rebuild). If the entry and its slot fit in the free
   space, write the entry at `heap_floor`, shift the slots above `pos` up
   by one word, write the slot. If they do not fit but would after
   compaction (`dead_bytes` large enough), `rebuild`, then insert. Else
   `split` (below), insert into the correct half, and insert the separator
   and the right half into the parent, which is the same procedure one
   level up. A root split allocates a new root with one separator.

The append case matters for recovery and for ascending workloads: when the
insert position is `count` (the new key is greater than every key in the
leaf) and the leaf is the rightmost leaf of the tree, `split` moves only
the new key into the right half instead of half the bytes. Leaves built by
ascending inserts are then full instead of half full. The rightmost test
is one comparison per path level (child index is the last on every
frame).

### Rebuild (pack)

`pack(src, prefix_len) -> Node*` allocates a node of the same capacity,
writes the prefix, and copies the live entries in slot order, constructing
each `V` in place, recomputing heads if the prefix changed, and leaving
`dead_bytes = 0`. It is the one function behind three needs: a clone of a
foreign node (a clone with its holes already compacted), compaction of an
owned node (pack, free the old allocation), and a prefix change (pack with
the new `prefix_len`). Cost is O(bytes in the node).

### Split

Choose the split index so that the live bytes on each side are balanced,
with at least one entry on each side. Left and right are packed fresh, each
with its own prefix, which is the common prefix of its first and last key.
The separator is the shortest string greater than the last key of the
left half and not greater than the first key of the right half:

```
cpl = common_prefix_length(left.last_key, right.first_key)
separator = right.first_key[0 .. cpl + 1)
```

This is suffix truncation. Separators are as short as the keys allow, so
inner nodes are small and the head of a separator is almost always
decisive. The old node is freed if owned, retired if foreign.

### erase

Descend; if absent, nothing changes. Make the path mutable. Destroy the
`V`, shift the slots down, add the entry size to `dead_bytes`. If the leaf
is now empty: free it (it is owned) and remove its child pointer from the
parent, which drops the separator to its left, or, for `first_child`, the
first separator and promotes that separator's child to `first_child`. An
inner node that becomes empty is removed the same way. If the root has one
child, the child becomes the root.

Nothing else. No rebalancing, no borrowing. A tree that has had half its
keys deleted at random is half full and stays correct; inserts refill it.
The `[memory]` churn tests decide whether a sibling merge is needed later.

### upsert

Single descent with the predicate at the leaf, as today: insert if absent,
replace if `should_replace(existing, incoming)`, return the displaced
value. Used by recovery to avoid a second descent.

### lower_bound, upper_bound, iteration

`lower_bound(key)` descends like `get` but records the path; at the leaf
the position is the first key `>= key`; if that is `count`, the iterator
advances to the next leaf through the stack. `upper_bound` is
`lower_bound` plus one step on an exact match. Forward advance is
`++index` within the leaf, else pop until a frame has a next child and
descend leftmost. Backward is symmetric. The reverse iterator wraps a
forward iterator and pre-decrements, exactly as `ReverseRadixTreeIterator`
does now, so the span it yields is into a live buffer.

The key buffer is `prefix + suffix` of the current entry, rebuilt on every
step. That is a copy of one key, up to 4 KiB and usually under 64 bytes,
against today's per-node `push_back`/`resize` along a path.

Value iterators (`value_begin`, `value_lower_bound` and reverse) are the
same stack without the buffer, returning `const V&` into the node.

### merge (recovery fan-in)

`merge(a, b, resolve)` consumes both inputs (#86's contract) and builds a
new lineage: two forward iterators, an ordered merge with `resolve` on
equal keys, and an append builder that fills leaves to capacity and stacks
inner levels as it goes. The result shares no node with either input, and
the inputs are freed when their handles are dropped.

`merge` is what `recovery_merge_results` calls, and the engine used to
fold its `W` partitions together with it pairwise, `log2(W)` levels deep.
Every surviving key is rewritten once per level, and the last level is
serial, so recovery got *worse* with more threads past four. That path is
now the radix tree's; the B+ tree takes §Range-partitioned recovery
instead, and `merge` is left as the two-way primitive the API promises.

### Range-partitioned recovery

`DB::recovery_load_ranged` (`db_recovery.cpp`, selected by
`BYTECASK_USE_BTREE`) replaces the fold with a partition:

1. Round-robin the hint files to `W` workers; each builds its own tree,
   exactly as before.
2. Pool the workers' separators and cut them into `R = W` splitters.
3. One thread per range merges that slice of all `W` trees, resolves by
   sequence, applies the pooled tombstones and bulk-loads the survivors.
4. Concatenate the `R` range-disjoint results.

Every surviving key is written once, in parallel, and the serial tail
rebuilds only the levels above the leaves — `O(entries / fanout)`.

Step 2 is what makes this cheap, and it is a property of the tree rather
than of the engine: a B+ tree's inner separators are *already* a uniform
one-per-leaf sample of its keys, so `sample_separators(n)` reads a few
hundred of them without touching a leaf. Only the *output* has to be
disjoint — each worker still reads whatever keys its own files held — so
nothing is shuffled and the phase costs two barriers. Measured bucket
balance is within 4% of even (max/mean 1.01–1.04) across every key shape
in `memory_profile`, at both 16 and 64 ranges.

Step 4 needs `BulkLoader::seal()`, which hands over a `LeafRun` — the
sealed leaves and the separators between them — instead of finishing a
tree, and `BulkLoader::concat()`, which stitches runs into one tree and
publishes under the highest tag among them (the chain frees a dead
version by tag interval, so a node tagged above the published version
would be taken for a later version's garbage).

Each sealed node has one owner at every instant, a failure partway
included: a run, a loader's level, or the inner node above it. A loader
destroyed on an error frees the children its levels own, and an inner
node frees its subtree. So a node joins a level in two steps:
`reserve_children` makes room, which may throw, and `adopt_child`, which
cannot, puts it there. `concat` computes every separator and reserves the
joined level before it moves a single leaf, then moves them all in
`adopt_runs`, which is `noexcept`. It used to add a run's leaves one at a
time and clear the run after its last, so a failed allocation in between
left those leaves owned by the run and the joining loader, and both freed
them. `build_parent` leaves a level's children in the level, and counts
those an inner node of the next level has adopted (`Level::adopted`); it
used to move the level out first, and a failure partway leaked every child
not yet under a parent.

This is deliberately *not* shared with the radix tree. A trie is
canonical: two radix trees agree on the shape of any subtree whose key
set they agree on, so their merge adopts whole subtrees by pointer and
does work proportional to the overlap rather than to `N`. Rebuilding the
key set into range slices would throw that away. A radix-native version
would merge structurally within a prefix range and would need per-node
subtree counts to pick balanced splitters — worth doing, but it is a
different algorithm and belongs to `main`, not here.

## Versions, transients and reclamation

A `PersistentBTree<V>` handle is `(root, size, version)`; copying it pins
the version in the `VersionChain`, destroying it unpins. `transient()` on
a handle starts a `BuildSession` and keeps a copy of the base handle, so
the base cannot die under the session. The session's tag comes from
`new_version_tag()`, a process-wide counter, not from the lineage: a node
may be mutated in place only by the session that created it, so tags must
be unique across every tree in the process, and a lineage's versions are
not consecutive.
`persistent() &&` publishes: the chain checks that the base has no
successor, records the new version, parks the session's retired nodes on
the live versions that still reach them, and frees the rest. A transient
nothing was written to returns the base handle and publishes nothing.

### Where a node becomes garbage

There are three sites, all in `BuildSession`, against four in #86:

1. **Superseded.** `mutable_copy` clones a foreign node: the source is
   retired.
2. **Replaced.** `rebuild` or `split` replaces a node: the old allocation is
   freed once the write has moved the root if owned, retired if foreign.
   Every write runs through `BuildSession::write`, the one place that moves
   the root and frees what a write replaced; freeing at once left the root
   on a freed node when an allocation failed between a split and
   `make_root`. A write that throws leaves the session refusing any other. (`split` of a foreign node
   is `mutable_copy` then `split`, so in practice a split always replaces
   an owned node.)
3. **Never published.** A session destroyed without `persistent()` frees
   every node it created, found by walking from its root and stopping at
   any node whose tag is not the session's, since a child is never newer
   than its parent, and the nodes a failed write had replaced, which the
   walk passes through without freeing. Its retired list is dropped.

The fourth site in #86, a dropped subtree, does not exist: a B+ tree
erase unlinks only nodes that are empty, and an emptied node is owned
because the path was made mutable before the erase. Every node this tree
ever unlinks is freed when the write that unlinked it completes.

Per single-key write the session retires the nodes on one path, three or
four, and creates their clones. That is the whole cost reclamation has to
absorb, and it is what makes the parked lists in the chain short.

### The chain, unchanged

`VersionChain` keeps its two contracts and one free rule from #86: a
version may be derived only from a version with no successor; `merge`
consumes sole-handle lineages; a node created by `S` and retired by `R` is
freed once no live version of its lineage has a tag in `[S, R)`;
retraction of a dead successor-less head frees what the dead segment
created (a walk from the dead root, stopping at nodes with a tag at or
below the newest live predecessor) and unparks what it retired.

The chain needs three things from the node type and gets them as a small
traits interface: `tag(node)`, `for_each_child(node, f)` (inner nodes only)
and `destroy(node)` (which destroys the `V`s of a leaf, then frees). The
module moves from `radix_tree.cppm` to `version_chain.cppm` with those as
template parameters and no other change. Its `[accounting]` tests come
with it.

The engine change that goes with the chain (`DB::resume` resets `head_`
to the published state before deriving) is part of #86 and lands with it.

What the B+ tree removes from the node: the retired bit and the atomic tag
word are already gone on the #86 branch; here the tag is a plain `u64` in
the header, written once at creation.

### Concurrency

Single writer, lock-free readers, as today. A reader holds an `EngineState`
whose `key_dir` handle pins one version; every node it can reach is
immutable and will not be freed while the pin is held. Publication order
is the engine's: the tree is complete before `state_.store()` (release),
readers `load` (acquire). Reclamation runs on whichever thread drops the
last pin of a version, under the chain's mutex, with the frees outside it,
unchanged.

The transient is used by one thread. Its iterators hold raw node pointers
and must not be alive across a mutation of the same session; the engine
already collects keys before erasing.

## Memory

Per key, for `V = KeyDirEntry` and a 4 KiB node: one slot (8 B), the
payload (16 B), the key suffix, and 3.5 B of alignment on average, divided
by the fill factor; the header is under 1 B per key. Fill is about 0.69
for random-order inserts (the classic B-tree result) and 0.9 or better for
ascending inserts with the append split.

The table applies that to the shapes `benchmarks/memory_profile.cpp`
measures, with the node prefix taken as what about 50 adjacent keys share.
The radix column is the measured RSS per key at 1M keys from
`docs/persistent_radix_tree_design.md` §7.6, which includes the engine's
fixed overhead, so it is somewhat generous to the radix tree. Both are
estimates until step 4 of the plan runs `memory_profile` on the real thing.

| Key shape | Key | Suffix in node | B+ tree est. | Radix measured | Ratio |
|---|---:|---:|---:|---:|---:|
| incremental (ascending) | 4 | 2 | 33 | 54 | 0.6 |
| uniform `key_N` | 8 | 3 | 44 | 54 | 0.8 |
| binary | 8 | 5 | 47 | 65 | 0.7 |
| uuidv7_binary | 16 | 10 | 54 | 51 | 1.1 |
| clustered | 16 | 5 | 47 | 83 | 0.6 |
| many_partitions | 13 | 9 | 53 | 105 | 0.5 |
| hash_prefixed | 24 | 8 | 51 | 60 | 0.9 |
| zipfian | 27 | 12 | 57 | 60 | 1.0 |
| uuidv7 text | 36 | 22 | 72 | 60 | 1.2 |
| prefixed uuidv7 | 44 | 25 | 76 | 50 | 1.5 |
| uuidv4_binary | 16 | 14 | 60 | 181 | 0.3 |
| sha256_bin | 32 | 30 | 83 | 409 | 0.2 |
| uuidv4_text | 36 | 33 | 88 | 434 | 0.2 |
| uuidv4_prefixed | 44 | 35 | 91 | 464 | 0.2 |
| sha256_hex | 64 | 60 | 127 | 881 | 0.15 |

Three conclusions:

- For random keys the B+ tree is three to seven times smaller. The radix
  tree pays a routing node per diverging byte; the B+ tree pays the key
  bytes once. This is the case where the radix tree is unusable today
  (840 MB for 1M SHA-256 hex keys).
- For short and moderately structured keys the two are within 20% either
  way, with the B+ tree ahead on wide-fanout shapes (`clustered`,
  `many_partitions`) where the radix tree's `Node48`/`Node256` tiers cost
  it.
- For long keys with structure shared deeper than one node's prefix
  (`prefixed uuidv7`, `uuidv7` text) the radix tree is 20 to 50% smaller.
  A node prefix captures the first level of sharing only. This is the
  honest cost of the change; the README's "~50 bytes per key" becomes
  "~50 to 75 bytes per key" for those shapes and the RAM sizing paragraph
  is updated accordingly.

Not counted: the retired nodes waiting on a live snapshot, which the
interval rule bounds by what the snapshot reaches, as today.

### Node pool

Every node is `kBTreeNodeBytes` (1 KiB); a node grown for a long key is
the exception. `NodePool` recycles nodes of that size. A batch allocates the nodes it path-copies on the thread that runs it,
almost always the committer, and the nodes they replace are freed wherever
the last version pinning them is released, usually a reader. A
general-purpose allocator returns those frees where the allocating thread
does not draw from them, so it keeps fetching fresh memory; the pool gives
them back to the next allocation instead.

- **give**, from any thread: onto the shared list, under its mutex, up to
  64 MiB; past that, `operator delete`.
- **take**: from the calling thread's cache. An empty cache takes up to 256
  nodes from the shared list and sorts them lowest address first, as a slab
  allocator hands memory out: in free order, recycled nodes scatter a new
  tree across memory (`engine_bench` `Get` −5%). The 256-node bound keeps a
  refill's lock hold and sort short and lets recovery threads share the
  pool (taking the whole list cost recovery 11% at 8 threads). A take also
  prefetches, for writing, the node the cache hands out next: a recycled
  node was last touched by the thread that freed it, and its taker writes
  over most of it (`docs/commit_pipeline_design.md`, *Node allocation*).
- A thread's cache, at most 256 nodes (256 KiB), returns to the shared
  list when the thread exits. The list is process-wide and never
  destroyed, so a free during process exit touches no dead mutex.
- Off under ASan and MSan, where recycled memory would hide a use after free
  or a read of unwritten bytes; on under TSan, which checks the pool's own
  synchronisation.

`bytecask.keydir_pool_bytes` reports the bytes on the shared list, not
the thread caches, so it can rise while a thread builds: the build takes
from its cache first, and the nodes it frees on the way go to the shared
list. What a build drew from the pool is the shared list and the
builder's cache together, which is what the `[node_pool]` tests measure,
each starting from an empty pool. The
measurements, under glibc and jemalloc, are in
`docs/commit_pipeline_design.md`, *Node allocation*.

### Node size, revisited

The blind tree (`docs/blind_leaf_btree_design.md`) took its leaf size from
measurement, 1 KiB, and kept 4 KiB inner nodes from D3. Counting node
allocations per commit on `commit_probe` (TPROC-C shape, 16 writers) showed
what that cost: a commit of 10 random updates copies 10 leaves and about 12
inner nodes. Random keys rarely share a parent, so each changed leaf copies
its own, and the estimate below (one path per commit, inner nodes copied
once per batch) does not hold for it. At 4 KiB the inner copies came to
about 45 KB per commit, four times the leaves'.

Every node 1 KiB, against 4 KiB inner nodes, both on `main` at 1fa2cea:

| | 4 KiB inner | 1 KiB | |
|---|---:|---:|---:|
| Blind tree height, 1M / 10M / 100M random keys | 3 / 4 / 4 | 4 / 5 / 6 | +1 / +1 / +2 |
| Same, structured (`prefixed`) keys | 4 / 4 / 5 | 5 / 6 / 7 | +1 / +2 / +2 |
| Inner fanout, 1M random keys | ~137 | ~27 | |
| Key directory B/key (`memory_profile`) | 13.6–19.2 | 13.7–19.2 | level |
| `commit_probe` serial µs/commit, 16 / 48 writers | 53.3 / 46.0 | 47.5 / 40.7 | −11% / −12% |
| `commit_probe` commits/s, 16 / 48 writers | 16,375 / 20,663 | 16,870 / 23,214 | +3.0% / +12.3% |
| HammerDB TPROC-C NOPM, 64 warehouses, 16 / 32 users | 207,028 / 224,548 | 217,572 / 231,663 | +5.1% / +3.2% |
| `engine_bench` `Get`, 1M / 10M keys | | | +8.5% / level |
| `engine_bench` `UUIDv4/Get` (random keys), 1M / 10M | | | −10.4% / −14.5% |
| `engine_bench` `Range50`, 1M | | | −4.0% |
| `engine_bench` `GetMT`, 1M, 4–32 threads | | | +2% to +19%, noisy |

`commit_probe` on tmpfs with jemalloc, one round. HammerDB fast profile on
`/mnt/bench`, one run per cell, alternating. `engine_bench` on tmpfs, two
rounds alternating; at 10M keys `Get` 228.5 / 231.3 ns against 226.2 /
227.9, `UUIDv4/Get` 402.9 / 404.2 ns against 482.9 / 460.7.

A smaller node is cheaper to copy and to search, and the tree gets taller:
random-key point reads, where every level is a cache miss, pay 10% at 1M
keys and 15% at 10M. Structured keys stay level or gain. ByteCaskDB's lead
on random keys over engines that sort or hash on disk is far larger than
that, while the serial section bounds every commit, so the write path won.
One node size also leaves the pool a single list. The keyed tree
(`BYTECASK_KEYDIR=btree`) follows with 1 KiB leaves, about
15 keys of 36 bytes each; it was not measured separately.

## Performance expectations

Stated before measuring so the benchmark can disagree.

**Point lookup.** The cost of a lookup is its chain of dependent cache
misses, not the bytes it touches. The B+ tree's chain is three nodes at 1M
keys and four at 100M. The top two levels are a few hundred to a few
thousand nodes touched by every operation, so they stay in cache; what
goes to DRAM is the leaf and, at 100M, the level above it. Inside a node
the slot array is contiguous and prefetched, so a level costs about two
dependent misses: the slots, then the one entry the head selected. That
is 2 to 4 DRAM round trips per `get`. The radix tree's chain for a
36-byte text key is 5 to 12 nodes (one per 7-byte prefix chunk plus one
per branch), each a serialized miss into a node allocated nowhere near
its siblings; its cached upper half does not shorten the cold lower half.
Expect `Get` equal or better; the tree is a minor part of the 728 ns p50,
most of which is the `pread`.

**Single-key commit.** The path copy is three or four packed nodes of
about 2.8 KiB each. The bytes are not the cost: a 2.8 KiB memcpy from
cache is about 30 ns. The cost is the cold leaf, 44 contiguous lines the
prefetcher streams from DRAM in 150 to 200 ns, plus three or four
allocations. The radix tree pays the same random write as five to eight
small clones, each a dependent miss into a cold node: the same 300 ns or
more, spent in a chain of misses instead of a streaming copy. Expect
`Put/NoSync` within noise and `Put/Sync` (7 ms per op) unaffected. The
gate allows −5% on `Put/NoSync` as the bound for acting, not as the
prediction.

Where the size constants matter is the copy volume per commit, which is
`depth × fill × node size`, for 36-byte keys and fill 0.69:

| Leaf / inner size | Depth 1M / 100M | Copied per commit 1M / 100M |
|---|---|---|
| 4 KiB / 4 KiB (default) | 3 / 4 | 8.5 / 11.3 KiB |
| 4 KiB / 2 KiB | 4 / 5 | 7.0 / 8.4 KiB |
| 4 KiB / 1 KiB | 4 / 6 | 4.9 / 6.3 KiB |
| 2 KiB / 2 KiB | 4 / 5 | 5.6 / 7.0 KiB |
| 2 KiB / 1 KiB | 5 / 6 | 4.2 / 4.9 KiB |

Copy volume scales as `size × log(N) / log(size)`, so smaller nodes help
slowly, and every step adds one level to every read. The inner size is
the cheaper lever: inner nodes are about 2% of nodes, so memory does not
move, and `capacity` is already a per-node header field, so a second
constant is not a second code path. The leaf size is the lever for
batched random writes (below). Both stay constants and the step 4 matrix
decides; the default is the read-first choice.

**Allocation.** Nodes are allocated with plain `new` and freed with
`delete`. A bounded freelist of whole nodes fed by reclamation (LMDB's
page freelist, in memory) is the first thing to try if `Put/NoSync`
misses its gate and `perf` attributes it to `malloc`/`free`, ahead of
changing node sizes. It is not in the design until that measurement
asks for it. An arena shared below node granularity is ruled out: it
would bring per-entry lifetime back.

**Batched writes.** After the first touch a node is owned and edited in
place with a slot shift and an entry write. Inner nodes are copied once
per batch; a batch of random keys copies one leaf per distinct leaf
touched, so the per-key cost is one cold leaf regardless of batch size,
and the leaf size is what halves it. A batch of nearby keys copies almost
nothing. Expect `MixedBatch`, `PutMT/Sync` and sysbench
within noise of #86, and `TransientSet` in `map_bench` faster: no node
promotion, no chain splitting.

**Range scans.** Keys inside a leaf are adjacent, one contiguous block
read sequentially, with one hop per 60 keys. The radix DFS visits at
least one scattered node per key. `Range50` gained 43% on the #86 branch
from removing refcount traffic alone; the B+ tree removes the walk.
Expect `Range50` and `Iterate` well ahead, `LowerBound` ahead by the same
argument as `Get`.

**Recovery.** Partition build per thread is an insert workload, roughly as
today. The fan-in merge is the risk (§merge) and has its own row in the
gate.

**Latency shape.** No operation does work proportional to fanout beyond a
memcpy of one node, and a split is bounded by two node packs. The
predictable-latency principle holds at least as well as today, where a
`Node256` clone is a 2 KiB copy.

## What changes in the engine

- `bytecaskdb/btree.cppm` (module `bytecask.btree`), new:
  `PersistentBTree<V>`, `TransientBTree<V>`, `BTreeIterator<V>`,
  `ReverseBTreeIterator<V>`, `BTreeValueIterator<V>`,
  `ReverseBTreeValueIterator<V>`, `BuildSession<V>`.
- `bytecaskdb/version_chain.cppm`, lifted from the #86 branch.
- `internals.cppm`: `EngineState::key_dir` and `RecoveryResult::key_dir`
  through one alias, `KeyDir = PersistentBTree<KeyDirEntry>`, and the same
  for its transient; `bytecask.cppm` uses the aliases. `u32_map.cppm`
  wraps the B+ tree; fixed 4-byte big-endian keys mean the head covers the
  whole key and the tie loop never runs.
- Recovery: `recovery_merge_results` unchanged in step 2; the
  range-parallel merge in step 3 if needed.
- `bytecaskdb/radix_tree.cppm`, its tests and its two design documents
  are removed in the last step, once the gates pass. Until then both trees
  build and the suite runs against the alias.
- Documentation: the key directory section of `docs/bytecask_design.md`,
  the README's opening paragraph (radix tree, per-key RAM figure) and its
  documentation table.

Not changed: the on-disk format, hint files, `EngineState` publication,
the commit pipeline, snapshots, the public API.

## Size estimate

| Part | Lines |
|---|---:|
| Node layout, prefix, slot search, pack, split | 350 |
| `BuildSession`: get, set, upsert, erase, root handling, discard | 400 |
| Handles, transient, publish, traits for the chain | 150 |
| Iterators, four kinds | 350 |
| Append builder and merge | 150 |
| **`btree.cppm`** | **~1,400** |
| `version_chain.cppm` (moved, not new) | ~400 |

Against 2,854 lines on `main` and 3,245 on the #86 branch for the radix
tree with its reclaimer inline. The count is a gate (§Plan), not a hope:
if the module lands above 2,000 lines something from the old design has
crept back and the review asks what.

## Tests

- Port `tests/radix_tree_test.cpp` (87 cases) and
  `tests/radix_tree_memory_test.cpp` (22 cases) to the new module; the
  behaviours they assert are the contract. Port the eight `[accounting]`
  cases from #86 with the chain.
- New B+ tree cases: split at every position including the append case;
  root split and root collapse; prefix shrink on insert and prefix growth
  on split; keys shorter than four bytes and keys equal in their first
  four suffix bytes (the tie loop); embedded zero bytes against zero
  padding; a 65,535-byte key alone in its node and the split that follows;
  empty key; erase to empty through several levels; a single-child inner
  node surviving and unwinding; `validate()` after every operation in a
  random model test against `std::map`.
- The `[model]` engine tests (random, batch-heavy, delete-heavy) under
  serial and parallel recovery, unchanged: the tree cannot make them
  diverge, but they exercise `merge` and `upsert`.
- Sanitizers: full suite under ASAN with `detect_leaks=1` and under TSAN
  (`scripts/run_sanitizer.sh`).
- Node size and vectorisation: a build check that
  `-Rpass=loop-vectorize` reports the slot loop, on x86-64 and arm64.

## Benchmarks and gates

Run per the repository rules: `python3 scripts/run_map_bench.py`
(with the `RadixTree/*` names kept as `KeyDir/*` so history stays
comparable), `python3 scripts/run_engine_bench.py --full`,
`scripts/run_memory_profile.py`, and the sysbench pair, interleaved
against the baseline (`main` after #86 merges).

| Gate | Pass |
|---|---|
| G1 | Full suite green; ASAN with leak detection and TSAN clean; accounting invariant holds |
| G2 | `memory_profile`: every shape within 15% of the estimate table, none above 1.5× the radix figure |
| G3 | `engine_bench` 1M: `Get` and `Range50` not worse; `Put/Sync`, `Del/Sync`, `MixedBatch/Sync`, `PutMT/Sync` 2–16 threads within ±3%; `Put/NoSync` not worse than −5% |
| G4 | Recovery 1M and 10M at 1/4/16 threads within ±10% (step 3 decides whether the parallel merge is needed) — **FAILS**: 1.31–1.56× slower than #86's radix tree |
| G5 | `map_bench`: `TransientSet`, `Get`, `LowerBound`, `Iterate` not worse; `PersistentSet` within ±10% |
| G6 | sysbench oltp_insert and oltp_write_only not worse than the #86 branch |
| G7 | `btree.cppm` under 2,000 lines, no per-node-type dispatch anywhere |

If G3's `Put/NoSync` fails: first a node freelist if `perf` shows
`malloc`/`free`, then a smaller inner node. If G2 fails: 2 KiB leaves.
Each is one constant or one small class, tried one at a time.

## Plan

Each step is a reviewed commit with the suite green.

| Step | Work | Done when |
|---|---|---|
| 0 | Review this document; settle the open questions below. Merge #86 first: its engine changes and `VersionChain` are the base. | Design approved, issue filed |
| 1 | `version_chain.cppm` lifted out with node traits; `btree.cppm` with layout, search, `BuildSession`, handles, iterators, append builder, `merge`; ported and new tests; accounting tests. Radix tree untouched. | Tree tests and `[accounting]` green under ASAN/TSAN |
| 2 | `KeyDir` alias in `internals.cppm`; `u32_map` on the B+ tree; engine on the alias. | Full suite, `[model]`, sanitizers green (G1) |
| 3 | Recovery: measure fan-in; implement the range-parallel merge if G4 fails. Done — `recovery_load_ranged` | G4 ❌ against #86 |
| 4 | Benchmarks and memory profile against the baseline; the 2 KiB node comparison; record rows in the CSVs and here. | G2, G3, G5, G6 |
| 5 | Remove `radix_tree.cppm`, its tests, benchmarks adapters and the two radix design documents; update `bytecask_design.md`, README, intro; close #84, #85 (or re-scope to the chain), #86's follow-ups. | G7; docs match the code |

## Open questions

1. **Node sizes.** 4 KiB leaves and 4 KiB inner nodes were proposed for
   read depth. Resolved: 1 KiB everywhere, by measurement on the blind
   tree, judged on `Get` at 10M keys and batched random writes together
   (§Node size, revisited).
2. **Lazy deletion.** No sibling merge in the first version. Accept, with
   the churn memory tests as the trigger for adding it?
3. **Order with #86.** Merge #86 first and build on its chain (proposed),
   or keep #86 open and lift `VersionChain` from the branch directly? The
   first gives the engine its gains now and a clean baseline for the
   gates.
4. ~~**Recovery merge scope.**~~ Settled: the sequential consuming merge
   shipped in step 2, G4 failed, and the range-partitioned merge landed as
   `recovery_load_ranged` in step 3. It is a separate function selected by
   `BYTECASK_USE_BTREE`, not a replacement for `recovery_load_parallel`,
   because the two trees want different merge strategies.
5. **README figure.** The per-key RAM paragraph will read "50 to 75 bytes
   per key for structured keys, 60 to 130 for random keys" instead of the
   current "~50". Acceptable framing?

## Implementation notes (first version)

Built on branch `claude/btree-design-bytecaskdb-vqjnzm`, tracked in #102.
The tree is exercised through its own tests, `map_bench` and an index-only
mode of `memory_profile`; the engine still uses the radix tree.

| Part | Where | Lines |
|---|---|---:|
| Tree: node layout, search, `BuildSession`, handles, iterators, merge, bulk load | `bytecaskdb/btree.cppm` | 2,073 |
| Reclaimer, lifted from #86 and abstracted over the node type | `bytecaskdb/version_chain.cppm` | 487 |
| Tests: 18 cases, 1.3M assertions, clean under ASAN with leak detection | `tests/btree_test.cpp` | 755 |

`btree.cppm` is 73 lines over the 2,000-line gate (G7) after the bulk
loader and the two range-merge primitives. About 250 of its lines are the
debug `validate()`, `stats()`, `sample_separators()` and `visit_nodes()`
support; moving the first two to a test-only header would put it back
under, and that is the intended fix rather than compressing the algorithms.
The second half of G7 holds unconditionally: there is no per-node-type
dispatch anywhere.

### What differs from the design above

- **Slot and entry layout.** A slot is `head << 32 | offset` with a 32-bit
  offset from the node end to the entry *start*, and the entry carries its
  own 16-bit suffix length: `[payload][u16 len][suffix]`. The design's
  16-bit offset could not address a 65,535-byte key's entry, and measuring
  from the entry end instead would have made the entry unparseable without
  its length. Cost: 2 bytes per key. The u16 length is the reason the tree
  rejects keys above 65,535 bytes with `std::length_error`, the same
  ceiling as the data file's `key_size` field.
- **Oversized nodes hold as many entries as fit.** With 32-bit offsets the
  "a node larger than `kNodeBytes` holds exactly one entry" rule is
  unnecessary. A rebuild with a shorter prefix or a split among giant keys
  allocates whatever the entries need, with no slack, so the next insert
  into it splits. The slack an oversized node does have is not
  dependable either: a compacting rebuild (dead bytes, or `own()` on a
  foreign node) sizes its copy to `max(kNodeBytes, contents)`, so a node
  grown for one large key shrinks back. `place()` therefore judges room
  for a compacting rebuild against `kNodeBytes`, not the node's current
  capacity, and re-checks after `own()`; judging it against the capacity
  let `insert_entry` write past the end of the rebuilt node (4 KiB keys
  through `del_range`, found by the chaos soak, #92).
- **An inner node can be emptied down to its first child**, keeping its
  prefix. `pack()` takes a prefix from entry 0, so it forces the prefix to
  zero when there are no entries; reading the missing entry 0 copied
  garbage into the rebuilt node's prefix, and the next rebuild of it
  crashed (also found through the soak).
- **Split point.** Three rules, in order (`BuildSession::split`):
  1. an entry at either end that alone shortens the node prefix by 8 bytes
     or more is split off on its own;
  2. an insert that continues the previous in-place insert into the same
     node (the header records `last_pos`) splits at the insert point;
  3. otherwise balanced by bytes.
  Rule 2 replaces the design's "rightmost path" rule and covers it. Both
  rules exist because of what the memory profile showed, below.
- **Clone is two memcpys** when the value type is trivially copyable, the
  prefix is unchanged and the node has no dead bytes (the common path copy).
  Otherwise `pack()` copies entry by entry. This is lever 4 from the write
  path analysis and it turned the single-version insert from 3× slower than
  the radix tree to faster.
- **`merge` is non-consuming.** It rebuilds a new lineage from two
  iterators and leaves the inputs alone; since nothing is shared with them,
  the consumption contract from #86 is not needed for it. It inserts through
  the ordinary `set`, so each key costs a descent; a dedicated append
  builder and the range-parallel recovery merge are still to do.
- **In-node search** samples 16 heads per node into a `hints` array in the
  header (64 bytes, the LeanStore technique the design mentions): the
  hints locate the run of about `count/17` slots that can hold the key,
  and only that run is scanned with the branch-free count (clang
  vectorises it at width 4, interleaved 4). `perf` had put the full-array
  scan at 35% of a lookup and 25% of an insert; a binary search over the
  heads traded it for branch misses and measured neutral, the hints cut
  lookups by 10 to 30%. A word-sized compare for short suffixes was tried
  in the same round and made lookups 3× slower at small sizes; reverted.
- **Split rules** grew from the two in the design to: outlier at either
  end alone; sequential insert splits at the insert point, and hands a
  foreign tail after the insert point its own node; balanced otherwise.
  `last_pos` survives rebuilds. See the fill story below.
- **Non-trivially-copyable values** (`std::shared_ptr<DataFile>` in the
  file registry) are supported: entries are copy-constructed and destroyed
  in place, never moved bitwise.

### Memory, index only, 1M keys, `KeyDirEntry` values

`BC_INDEX_ONLY=btree|radix ./memory_profile` builds only the tree from a
key shape, one transient per 100 keys as the engine does, and reports the
jemalloc heap delta. Bytes per key:

| Key shape | Key | Fill | Leaf prefix / suffix | B+ tree | Radix | Ratio |
|---|---:|---:|---:|---:|---:|---:|
| uniform `key_N` | 5–10 | 0.60 | 7.3 / 2.8 | 57 | 48 | 1.18 |
| incremental | 1–7 | 0.60 | 3.3 / 2.7 | 56 | 48 | 1.17 |
| uuidv7 text | 36 | 1.00 | 11.9 / 24.1 | 58 | 52 | 1.12 |
| binary | 8 | 0.71 | 3.9 / 4.1 | 47 | 45 | 1.05 |
| prefixed UUIDv7 | 42 | 0.99 | 41.5 / 2.5 | 34 | 45 | 0.76 |
| many_partitions | 13 | 0.67 | 4.6 / 8.4 | 63 | 83 | 0.76 |
| zipfian | 5–27 | 0.95 | 23.3 / 4.1 | 35 | 53 | 0.66 |
| hash_prefixed | 24 | 0.99 | 20.9 / 3.1 | 33 | 53 | 0.63 |
| clustered | 16 | 0.99 | 13.3 / 3.4 | 33 | 62 | 0.53 |
| uuidv7_binary | 16 | 0.99 | 5.0 / 11.0 | 42 | 80 | 0.52 |
| uuidv4_binary | 16 | 0.70 | 1.0 / 15.0 | 71 | 139 | 0.51 |
| sha256_bin | 32 | 0.70 | 1.0 / 31.0 | 96 | 299 | 0.32 |
| uuidv4_text | 36 | 0.70 | 2.8 / 33.2 | 96 | 313 | 0.31 |
| uuidv4_prefixed | 42 | 0.70 | 10.2 / 33.8 | 96 | 333 | 0.29 |
| sha256_hex | 64 | 0.70 | 2.9 / 61.1 | 133 | 628 | 0.21 |

The radix column is the same index-only measurement, so the two are
directly comparable (the estimate table earlier in this document used RSS
figures from the radix design document, which are not).

The first build measured `prefixed` at 127 B/key with leaves 28% full,
and the fix took three rounds, each found by printing the leaf-size
histogram and, in the end, logging every split:

1. The leaf receiving one key family's ascending stream also holds the
   first key of the next family, so its prefix is empty, its entries three
   times larger, and it fills at 56 keys; every balanced split then leaves
   a 32-key half behind. Split rules 1 and 2 (outlier isolation, split at
   the insert point on sequential inserts) took this to 63% fill.
2. A prefix-shrink rebuild (the hex counter rolling a digit) produced a
   fresh node that had forgotten `last_pos`, so the next split on it was
   balanced. `rebuild` now preserves `last_pos`; the entries and their
   order are unchanged by a rebuild, so the evidence is still valid.
3. The split log then showed the real residue: a leaf of 55 keys splitting
   at position 31, thousands of times. A 24-key tail of the *next* family
   was travelling along in the right node of every sequential split, and
   each split abandoned a 31-key leaf. Rule 2 now checks whether the
   entries after the insert point share far less with the new key than its
   predecessor does, and if so gives them a node of their own. `prefixed`
   went to 99% fill and 34 B/key, and `hash_prefixed`, `zipfian` and
   `clustered`, which have the same structure, from 47–65 to 33–35.

These shapes are the workload of several tables growing at once, which
is what the MariaDB plugin does, so they had to be fixed in the split
rather than dismissed as benchmark artefacts. A consequence to know about:
a leaf filled by a sequential stream is 100% full, so a later random
insert into it splits at once, as in any B-tree without a fill reserve.

What remains on the structured shapes is the entry floor: a 16-byte value,
a 2-byte length and a suffix, rounded to 8, plus an 8-byte slot, is 32
bytes per key before fill, against the radix tree's 40-byte leaf that
carries no key bytes at all for a compressed suffix. Fill of 0.60 on the
mixed-order shapes (`uniform`, `incremental`: numeric insert order is not
lexicographic order) is the other factor; random order gives 0.69.

### `map_bench`, B+ tree over radix tree on `main`, before the search hints

| Benchmark | N | RadixTree | B+ tree | B+ / Radix |
|---|---:|---:|---:|---:|
| Get | 1000 | 33.9 ns | 68.9 ns | 2.03 |
| Get | 10000 | 48 ns | 60.2 ns | 1.25 |
| Get | 100000 | 59.2 ns | 97.9 ns | 1.65 |
| Iterate | 1000 | 2.71e+04 ns | 7.96e+03 ns | 0.29 |
| Iterate | 10000 | 2.71e+05 ns | 8.13e+04 ns | 0.30 |
| IterateBinary | 1000 | 4.85e+04 ns | 6.29e+03 ns | 0.13 |
| IterateBinary | 10000 | 3.06e+05 ns | 5.9e+04 ns | 0.19 |
| LowerBound | 1000 | 213 ns | 135 ns | 0.63 |
| LowerBound | 10000 | 247 ns | 127 ns | 0.51 |
| LowerBound | 100000 | 296 ns | 162 ns | 0.55 |
| LowerBoundBinary | 1000 | 367 ns | 95.3 ns | 0.26 |
| LowerBoundBinary | 10000 | 385 ns | 176 ns | 0.46 |
| LowerBoundBinary | 100000 | 574 ns | 197 ns | 0.34 |
| MergeDisjoint | 1000 | 1.58e+04 ns | 1.08e+05 ns | 6.81 |
| MergeDisjoint | 10000 | 1.57e+05 ns | 2.09e+06 ns | 13.32 |
| MergeDisjoint | 100000 | 1.85e+06 ns | 2.82e+07 ns | 15.26 |
| MergeOverlapping | 1000 | 4.11e+04 ns | 1.07e+05 ns | 2.60 |
| MergeOverlapping | 10000 | 4.47e+05 ns | 2.11e+06 ns | 4.73 |
| MergeOverlapping | 100000 | 5.46e+06 ns | 2.88e+07 ns | 5.28 |
| MergeOverlappingBinary | 1000 | 5.67e+04 ns | 7.17e+04 ns | 1.26 |
| MergeOverlappingBinary | 10000 | 4.78e+05 ns | 1.4e+06 ns | 2.94 |
| MergeOverlappingBinary | 100000 | 1.46e+07 ns | 1.3e+07 ns | 0.90 |
| PersistentSet | 1000 | 4.94e+05 ns | 4.25e+05 ns | 0.86 |
| PersistentSet | 10000 | 6.71e+06 ns | 5.73e+06 ns | 0.85 |
| PersistentSet | 100000 | 9.24e+07 ns | 5.72e+07 ns | 0.62 |
| ReverseIterate | 1000 | 2.63e+04 ns | 8.07e+03 ns | 0.31 |
| ReverseIterate | 10000 | 2.64e+05 ns | 8.05e+04 ns | 0.30 |
| SplitBuildMerge | 1000 | 1.32e+05 ns | 2.35e+05 ns | 1.79 |
| SplitBuildMerge | 10000 | 1.48e+06 ns | 3.61e+06 ns | 2.43 |
| SplitBuildMerge | 100000 | 1.92e+07 ns | 4.99e+07 ns | 2.60 |
| SplitBuildMergeOverlapping | 1000 | 1.61e+05 ns | 2.55e+05 ns | 1.58 |
| SplitBuildMergeOverlapping | 10000 | 1.98e+06 ns | 3.99e+06 ns | 2.02 |
| SplitBuildMergeOverlapping | 100000 | 2.51e+07 ns | 5.39e+07 ns | 2.14 |
| SplitBuildMergePrefixed | 1000 | 2.16e+05 ns | 2.11e+05 ns | 0.98 |
| SplitBuildMergePrefixed | 10000 | 2.23e+06 ns | 2.53e+06 ns | 1.14 |
| SplitBuildMergePrefixed | 100000 | 2.69e+07 ns | 3.93e+07 ns | 1.46 |
| TransientGet | 1000 | 35.4 ns | 70.8 ns | 2.00 |
| TransientGet | 10000 | 47.7 ns | 61.9 ns | 1.30 |
| TransientGet | 100000 | 57.5 ns | 97.9 ns | 1.70 |
| TransientSet | 1000 | 1.15e+05 ns | 1.27e+05 ns | 1.10 |
| TransientSet | 10000 | 1.42e+06 ns | 2.42e+06 ns | 1.71 |
| TransientSet | 100000 | 2.41e+07 ns | 1.64e+07 ns | 0.68 |
| TransientSetPrefixed | 1000 | 2.13e+05 ns | 1.16e+05 ns | 0.54 |
| TransientSetPrefixed | 10000 | 2.31e+06 ns | 1.27e+06 ns | 0.55 |
| TransientSetPrefixed | 100000 | 2.77e+07 ns | 2.02e+07 ns | 0.73 |
| TransientUpdate | 1000 | 2.21e+05 ns | 5.88e+04 ns | 0.27 |
| TransientUpdate | 10000 | 2.46e+06 ns | 9.8e+05 ns | 0.40 |
| TransientUpdate | 100000 | 2.97e+07 ns | 1.07e+07 ns | 0.36 |
| UpperBound | 1000 | 238 ns | 150 ns | 0.63 |
| UpperBound | 10000 | 282 ns | 141 ns | 0.50 |
| UpperBound | 100000 | 321 ns | 186 ns | 0.58 |

Scans are where the design expected them: ordered iteration and
lower/upper bound are 2 to 8× faster. The one-version-per-key
`PersistentSet` is faster once the clone became a memcpy, `TransientUpdate`
and `TransientSetPrefixed` are 1.5 to 3× faster, and `TransientSet` is
mixed (slower at 1k and 10k keys, faster at 100k). Point lookup is the row
behind: 1.3 to 2× the radix tree's time in the tree alone. Vectorisation is confirmed and a binary search did
not help, so the cost is the fixed work per level (prefix compare, head,
tie compare) times the depth. It is a minor fraction of the engine's
728 ns `Get`, and the engine gate (G3) is the number that matters; the
tree-level row is recorded here so the follow-up has a baseline.

`merge` is 5 to 15× slower because it rebuilds instead of sharing
subtrees, as the design said it would; `SplitBuildMerge`, the recovery
shape, is 1.5 to 2.6× slower. The append builder and range-parallel merge
from the design are the follow-up, gated by the recovery rows of
`engine_bench`.

### Against the radix tree of PR #86

`main`'s radix tree carries per-child reference counts; #86 removes them
and is the fairer write baseline. Built from `radix-epoch-reclamation`
with the same `TransientInsertBatch` added (branch
`claude/pr86-map-bench-insert-batch`), run back to back with this branch's
binary on the same host, after the hints and the split-rule fixes.
`TransientInsertBatch` is the engine's write shape: a transient on an
existing tree, a lookup then a set for each of 100 new keys, publish.

| Benchmark | N | Radix main | Radix #86 | B+ tree | B+ / #86 |
|---|---:|---:|---:|---:|---:|
| Get | 1000 | 43.2 ns | 39.1 ns | 70.7 ns | 1.81 |
| Get | 10000 | 55.8 ns | 50.3 ns | 43.4 ns | 0.86 |
| Get | 100000 | 68.5 ns | 60.8 ns | 76.9 ns | 1.26 |
| Iterate | 1000 | 28.1 us | 16.2 us | 8.38e+03 ns | 0.52 |
| Iterate | 10000 | 278 us | 160 us | 84.2 us | 0.53 |
| LowerBound | 1000 | 211 ns | 110 ns | 130 ns | 1.18 |
| LowerBound | 10000 | 252 ns | 133 ns | 113 ns | 0.85 |
| LowerBound | 100000 | 307 ns | 149 ns | 140 ns | 0.94 |
| PersistentSet | 1000 | 489 us | 315 us | 428 us | 1.36 |
| PersistentSet | 10000 | 6.79e+03 us | 3.56e+03 us | 5.84e+03 us | 1.64 |
| PersistentSet | 100000 | 9.72e+04 us | 4.67e+04 us | 5.65e+04 us | 1.21 |
| SplitBuildMerge | 1000 | 129 us | 98.1 us | 239 us | 2.43 |
| SplitBuildMerge | 10000 | 1.59e+03 us | 1.18e+03 us | 3.86e+03 us | 3.27 |
| SplitBuildMerge | 100000 | 1.98e+04 us | 1.33e+04 us | 5.04e+04 us | 3.78 |
| TransientGet | 1000 | 41.1 ns | 38.6 ns | 68.8 ns | 1.78 |
| TransientGet | 10000 | 54.4 ns | 50.7 ns | 44.2 ns | 0.87 |
| TransientGet | 100000 | 65.9 ns | 60.8 ns | 76.9 ns | 1.26 |
| TransientInsertBatch | 1000 | 21.4 us | 14.2 us | 31 us | 2.18 |
| TransientInsertBatch | 10000 | 23 us | 16.4 us | 21.7 us | 1.33 |
| TransientInsertBatch | 100000 | 23.7 us | 17.9 us | 20.5 us | 1.15 |
| TransientSet | 1000 | 117 us | 74.5 us | 122 us | 1.64 |
| TransientSet | 10000 | 1.46e+03 us | 951 us | 2.33e+03 us | 2.45 |
| TransientSet | 100000 | 2.55e+04 us | 1.78e+04 us | 1.46e+04 us | 0.82 |
| TransientSetPrefixed | 1000 | 213 us | 124 us | 101 us | 0.81 |
| TransientSetPrefixed | 10000 | 2.28e+03 us | 1.4e+03 us | 1.28e+03 us | 0.91 |
| TransientSetPrefixed | 100000 | 2.73e+04 us | 1.57e+04 us | 1.93e+04 us | 1.23 |
| TransientUpdate | 1000 | 221 us | 148 us | 53.3 us | 0.36 |
| TransientUpdate | 10000 | 2.51e+03 us | 1.56e+03 us | 911 us | 0.59 |
| TransientUpdate | 100000 | 3.05e+04 us | 1.87e+04 us | 9.23e+03 us | 0.49 |

Against #86 the B+ tree is level or ahead on most of the tree at engine
scale and behind on two things. Behind: inserting new keys one version at
a time (1.2 to 1.6×) and the batched insert at small trees (2.2× at 1k
keys, 1.15× at 100k), both of which are the point lookup plus the slot
shift in a wide leaf; and `merge`, by design. Ahead: overwrites (0.4 to
0.6×), scans (0.5×), prefixed builds at small sizes, `LowerBound` at 10k
and 100k, and `Get` at 10k. `Get` at 100k is 1.26× and at 1k 1.8×; the
1k case is two levels and is not understood yet.

### Engine benchmarks, first integration

The engine builds and runs on either tree (`BYTECASK_KEYDIR=radix` selects
the radix tree; the B+ tree is the default), and the
full suite passes on both: 1494 cases, 11.4M assertions on the radix tree
and 8.7M on the B+ tree. Not one line of the engine needed a B+ tree
specific change; the tree's surface matched `EngineState`'s use as designed.

Two engine paths did need fixing, both ported from #86, because the B+ tree
enforces the version chain contract that the radix tree never has:
`EngineState::degraded_copy` marks a plain copy instead of deriving a
version from a state that may already have a successor, and `DB::resume`
drops the failed flush's heads before it derives. Without them 87 proof
cases failed with `a version that already has a successor cannot be derived
from again`. Both are no-ops on the radix tree.

`engine_bench`, 1M keys, 4 vCPUs, built without the RocksDB comparison
rows. Three interleaved rounds, radix then B+ tree inside each round so
host drift hits both sides, each round the median of 3 repetitions at 2s.
The spread column is the largest round-to-round ratio over the smallest,
and is what decides whether a row means anything.

| Operation | Radix | B+ tree | B+ / Radix | spread |
|---|---:|---:|---:|---:|
| Range-50 | 333 Kscans/s | 608 Kscans/s | 1.82 | 1.01x |
| Put (NoSync) | 172 Kops/s | 190 Kops/s | 1.10 | 1.01x |
| Put (Sync) | 7.3 Kops/s | 7.3 Kops/s | 1.02 | 1.20x |
| MixedBatch (Sync) | 305 Kops/s | 313 Kops/s | 0.99 | 1.19x |
| Get | 4.87 Mops/s | 4.51 Mops/s | 0.93 | 1.03x |

A ratio above 1 favours the B+ tree. The three rows with a 1 to 3% spread
are real: range scans 82% faster, no-sync puts 10% faster, point reads 7%
slower. The two sync rows have a 20% spread from fdatasync variance and
support nothing stronger than parity. `Del/Sync` is excluded entirely,
because its repetitions after the first delete keys that are already gone,
so it reports 1.9 Mops/s at 170% variance and measures nothing.

Against gate G3: `Range50` passes comfortably and `Put/NoSync` is better
than its −5% bound. `Put/Sync` and `MixedBatch` sit inside ±3% once
interleaved. `Get` is 7% slower and fails. That gap is far smaller than
the tree's own 26 to 80%, because the `pread` dominates a point read, so
only about a quarter of the tree's disadvantage reaches the engine.

Method matters here and cost a correction. The first pass ran every radix
row, then every B+ row. Its three low-spread rows came out the same, but
both sync rows drifted about 10 points in the B+ tree's favour and were
reported as wins when they are parity. Repeat variance within one run was
at or below 6% throughout, which measures only that a run is
self-consistent, not that two separately scheduled runs are comparable.

Concurrent reads (`GetMT`) need care on this host but are measurable.
Five interleaved rounds, data directory on tmpfs, threads pinned with
`taskset -c 0-3`, five-second windows, five repetitions per round, and the
directory cleared between runs. Absolute throughput still swings about 2x
round to round, but the per-round ratio is steady, because the two
binaries run adjacent in time and see the same machine state:

| Round | 2T radix | 2T B+ | ratio | 4T radix | 4T B+ | ratio |
|---|---:|---:|---:|---:|---:|---:|
| 1 | 4.93 M | 4.82 M | 0.98 | 3.35 M | 3.82 M | 1.14 |
| 2 | 4.96 M | 4.72 M | 0.95 | 3.45 M | 3.50 M | 1.01 |
| 3 | 2.55 M | 2.72 M | 1.07 | 3.12 M | 3.76 M | 1.21 |
| 4 | 2.68 M | 2.61 M | 0.98 | 3.34 M | 3.73 M | 1.12 |
| 5 | 4.90 M | 4.59 M | 0.94 | 6.40 M | 5.93 M | 0.93 |

Concurrent reads are level at two threads (median ratio 0.98) and about
12% faster on the B+ tree at four (median 1.12). Note this is the opposite
sign to the single-threaded `Get` row, which is 7% slower, so no single
explanation covers both and neither gap is large.

The statistic matters more than the setup here. An earlier three-round
pass took best-of per binary and reported the B+ tree 27% slower; those
two maxima came from different rounds and different machine states, and
the number was wrong. Interleaving exists so that the two binaries share
a machine state, and aggregating across rounds throws that away. Compare
within a round, then summarise the ratios.

Scaling from two to four threads, measured within a round because both
thread counts run in one process, ranges from 0.68x to 1.31x for the radix
tree and 0.74x to 1.43x for the B+ tree. The rounds where four threads are
slower than two are slower for both trees, so that is the host and not a
property of either structure. When the host behaves, both scale about
1.3x.

Recovery, 1M keys, interleaved rounds on tmpfs with `taskset -c 0-3`,
best of two rounds (the two rounds agree within 3% on every cell). The
middle column is the first integration, where `merge` rebuilt its result
by calling `set()` per key; the fourth is the same code with `merge` built
through the bulk loader instead.

| Threads | Radix | B+ rebuild merge | B+ bulk merge | bulk / radix |
|---:|---:|---:|---:|---:|
| 1 | 414 ms | 425 ms | 377 ms | 0.91 |
| 2 | 216 ms | 532 ms | 259 ms | 1.20 |
| 4 | 128 ms | 809 ms | 244 ms | 1.91 |
| 8 | 139 ms | 1260 ms | 350 ms | 2.52 |
| 16 | 136 ms | 2290 ms | 578 ms | 4.25 |

The bulk loader is worth 3.3x at four threads and 4.0x at sixteen, and it
changes the shape of the curve: recovery now improves from one to four
threads where before it got monotonically worse. The radix column moved
less than 7% from the earlier non-interleaved run, so the middle and right
columns are comparable.

It still failed gate G4, and the curve still turned upward past four
threads, which was the fan-in and nothing else: sixteen threads meant
sixteen partitions and four merge levels, each passing every key through
an iterator and an append at about 145 ns per key per level.

### Recovery after the range partition

`recovery_load_ranged` removes the fan-in (see §Range-partitioned
recovery). Three interleaved rounds, 1M keys, data directory on tmpfs,
`taskset -c 0-3`, three iterations per cell, median within a round. The
ratio is radix over B+, so above 1 the B+ tree is faster:

| Threads | R1 radix | R1 B+ | R2 radix | R2 B+ | R3 radix | R3 B+ | median ratio |
|---:|---:|---:|---:|---:|---:|---:|---:|
| 1 | 395 ms | 406 ms | 402 ms | 410 ms | 407 ms | 400 ms | 0.98 |
| 2 | 225 ms | 227 ms | 233 ms | 228 ms | 225 ms | 222 ms | 1.01 |
| 4 | 135 ms | 126 ms | 146 ms | 119 ms | 145 ms | 119 ms | **1.22** |
| 8 | 137 ms | 125 ms | 143 ms | 128 ms | 132 ms | 128 ms | 1.09 |
| 16 | 139 ms | 128 ms | 130 ms | 127 ms | 124 ms | 134 ms | 1.03 |

**This table uses the wrong baseline, and the conclusion drawn from it
was wrong.** It compares against `main`'s radix tree. #86 is the branch
that matters — its headline change is removing per-child refcounts, and
subtree adoption is exactly what the recovery fan-in does `log2(W)` times
over. Measured against it (see §Against #86's radix tree), the B+ tree is
30–60% slower at every thread count and **G4 fails**. The rest of this
subsection is kept as the record of the intermediate step, not as a
result. Read against `main`'s radix tree it said: −2% at one thread, +22%
at four, +3% at sixteen. Against the bulk-merge column above, the
same B+ binary went from 244 ms to 119 ms at four threads and from 578 ms
to 128 ms at sixteen. The curve no longer turns upward; it now has the
same shape as the radix tree's, because both are bounded by the same
thing — this host has four cores, so eight and sixteen threads
oversubscribe and neither tree improves past four.

### Against #86's radix tree

`main`'s radix tree is not the baseline this work has to beat: #86 is.
To compare the trees rather than two branches that also differ in engine
code, #86 was merged onto this branch so both key directories build from
one engine, selected by `BYTECASK_KEYDIR`. Three interleaved rounds, 1M
keys, same protocol as above, median of three rounds:

| Threads | `main` radix | #86 radix | B+ tree | B+ / #86 |
|---:|---:|---:|---:|---:|
| 1 | 400 ms | **269 ms** | 402 ms | 1.49 |
| 2 | 217 ms | **141 ms** | 222 ms | 1.56 |
| 4 | 131 ms | **87 ms** | 120 ms | 1.38 |
| 8 | 137 ms | **92 ms** | 118 ms | 1.31 |
| 16 | 128 ms | **95 ms** | 123 ms | 1.38 |

The per-round ratios are 1.38–1.52, 1.51–1.63, 1.38–1.43, 1.13–1.36 and
1.30–1.39 — every round at every thread count, so this is not variance.

**G4 fails.** The B+ tree is 30 to 60% slower than the key directory it
would replace, and the range partition does not close the gap: #86's
radix tree beats it while still running the *pairwise fan-in* this branch
replaced. Two things follow.

First, the fan-in was never the radix tree's problem. #86 recovers in
87/92/95 ms at 4/8/16 threads — already flat — because a trie is
canonical and its merge adopts disjoint subtrees by pointer, so each
fan-in level costs overlap rather than `N`. Removing per-child refcounts
made that adoption nearly free. The range partition was a fix for a
weakness the B+ tree has and the radix tree does not.

Second, the earlier conclusion confounded two variables. It compared the
B+ tree on a new algorithm against the radix tree on the old one, and
credited the tree for what was partly the algorithm. The controlled
comparison is the table above: best available algorithm per tree, one
engine, interleaved. On that basis recovery is a clear loss for the B+
tree, and it is the one gate where the two structures differ by more than
noise.

What is still unmeasured is the radix tree under the range partition. It
would need per-node subtree counts to pick balanced splitters, and the
numbers above suggest it has little to gain, but that is an argument, not
a measurement.

### The four-core caveat

The four-core caveat on the sixteen-thread rows. The fan-in
removal is supposed to pay most where `log2(W)` is largest, and four
cores cannot show that. The README's recovery table was measured on a
16-thread machine; re-running there is what would confirm the shape.

Note the numbers above come from `engine_bench` run directly, under
`BYTECASK_KEYDIR=btree` and `BYTECASK_NO_ROCKSDB=1`. They are not written
to `benchmarks/engine_bench_results.csv`: at the time they were taken that
file tracked the default build on `main` — the radix tree — and rows from a
different key directory would not have been comparable with the history in
it. The default has since changed, so new rows written to that file describe
the B+ tree and are not comparable with the rows above them either. The file
needs a key-directory column before it can hold both.

### Next steps

1. Point lookup, worth 10% of `Get` at the engine level, and the same
   work sets the insert cost against #86: cut the per-level fixed cost,
   and try 2 KiB leaves for the short-key shapes where the scan and the
   slot shift are longest.
2. The merge inner loop, which the range merge inherits: 145 ns per key
   is higher than the 50 to 60 ns the components suggest. The forward
   iterator rebuilds its key buffer on every advance and
   `BulkLoader::append` copies the key again into its arena; handing the
   loader the iterator's buffer directly would avoid one of those copies.
3. Re-run recovery on a 16-thread host.
4. `u32_map` on the B+ tree. Done for `file_stats` only, and since undone:
   `file_stats` is a patch map over the paged table (#367), because a commit
   updating the keyed tree once per file it touched cost 5 µs of a 45 µs
   serial section, and the keyed `PersistentU32Map` was removed. `files` is read
   on every record access, and the B+ tree's general search costs more per
   lookup than the radix tree's (8.9 against 6.8 ns at one entry, 45 against
   23 ns at 1024): on the keyed tree `Range50` lost 8%. `files` is a
   direct-addressing table instead (`PersistentU32Table`, paged since
   #380), which made `Range50` 14% faster than on the radix tree. Smaller nodes did not help
   the B+ tree: a one-entry lookup costs ~9 ns at 4096, 1024, 512 and 256
   bytes, and 256 is slower at 64 entries and up.
5. Sibling merge on delete, gated by the churn memory tests (D6).

## References

- Graefe, *Modern B-Tree Techniques* (2011): suffix truncation, prefix
  truncation, fence keys.
- Leis, Haubenschild, Neumann, *LeanStore* (ICDE 2018) and Neumann,
  Freitag, *Umbra* (CIDR 2020): heads and hints in slotted B-tree nodes.
- Okasaki, *Purely Functional Data Structures* (1998): path copying.
- Fraser, *Practical lock-freedom* (2004): epoch-based reclamation and its
  stalled-reader problem.
- `docs/radix_tree_epoch_reclamation_design.md` (#86 branch): the
  reclaimer this design reuses, and the review that shaped it.
