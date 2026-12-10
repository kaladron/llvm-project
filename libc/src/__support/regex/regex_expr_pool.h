//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
///
/// \file
/// Pool for Regular Expression AST nodes (Class Definitions).
///
//===----------------------------------------------------------------------===//

#ifndef LLVM_LIBC_SRC___SUPPORT_REGEX_REGEX_EXPR_POOL_H
#define LLVM_LIBC_SRC___SUPPORT_REGEX_REGEX_EXPR_POOL_H

#include "hdr/stdint_proxy.h"
#include "hdr/types/size_t.h"
#include "src/__support/CPP/array.h"
#include "src/__support/CPP/span.h"
#include "src/__support/CPP/unique_ptr.h"
#include "src/__support/error_or.h"
#include "src/__support/libc_assert.h"
#include "src/__support/macros/config.h"
#include "src/__support/macros/optimization.h"
#include "src/__support/regex/regex_ast.h"

namespace LIBC_NAMESPACE_DECL {
namespace regex {

/// An arena-based pool for Regular Expression AST nodes.
///
/// This class manages the allocation and hash-consing of Expr nodes. All
/// nodes created through this pool are owned by it and will be freed when
/// the pool is destroyed. Hash-consing ensures that identical expressions
/// are represented by the same ExprId, enabling fast comparison and
/// derivative normalization.
class ExprPool {
  /// Internal storage block for AST nodes.
  ///
  /// Blocks are allocated on demand to avoid large contiguous allocations.
  struct Block {
    /// Number of Expr nodes stored in each block (32 nodes * 16B = 512B).
    static constexpr size_t NODES_PER_BLOCK = 32;
    /// The actual storage for Expr nodes.
    cpp::array<Expr, NODES_PER_BLOCK> nodes{};
  };

  static constexpr size_t NODES_PER_BLOCK = Block::NODES_PER_BLOCK;
  /// Initial directory capacity for 8 blocks (64B), holding up to 256 nodes
  /// before directory growth.
  static constexpr size_t INITIAL_BLOCKS_CAPACITY = 8;
  /// Initial capacity for 4 unique ByteSets (4 * 32B = 128B), allocated lazily
  /// on the first multi-bit ByteSet so pure literal patterns allocate 0 bytes.
  static constexpr size_t INITIAL_BYTE_SETS_CAPACITY = 4;
  /// Initial power-of-two hash table size: 64 slots (256B), holding up to 44
  /// unique nodes at 70% max load factor while keeping initial pool footprint
  /// at 512B + 64B + 256B = 832B (< 1 KiB).
  static constexpr size_t INITIAL_HASH_CAPACITY = 64;
  /// Scaling factor used when growing dynamic pool arrays and hash tables.
  static constexpr size_t GROWTH_FACTOR = 2;
  /// Grow the hash table when occupancy reaches 70% (7 / 10) to keep
  /// triangular-probing chains short without floating-point arithmetic.
  static constexpr size_t MAX_LOAD_NUMERATOR = 7;
  static constexpr size_t MAX_LOAD_DENOMINATOR = 10;

  /// Directory of allocated Gen-0 blocks (immutable after freeze).
  cpp::unique_ptr<cpp::unique_ptr<Block>[]> blocks;
  size_t block_capacity = 0;
  size_t block_count = 0;
  /// Directory of allocated Gen-1 runtime blocks (mutated only under lock).
  cpp::unique_ptr<cpp::unique_ptr<Block>[]> gen1_blocks;
  size_t gen1_block_capacity = 0;
  size_t gen1_block_count = 0;
  /// Total number of nodes allocated across Gen-0 and Gen-1 blocks.
  ExprId node_count = 0;
  /// Frozen Gen-0 node count set by freeze_compile_generation().
  ExprId base_node_count = 0;
  /// Effective node cap (MAX_NODE_LIMIT by default; raised during
  /// reverse_expr() so reversed_root does not halve forward pattern capacity).
  size_t node_limit = MAX_NODE_LIMIT;
  /// Per-pool hash seed mixed once at initialisation to deter hash clustering.
  uint32_t hash_seed = 0;
  bool frozen = false;

  /// Lazily allocated array of deduplicated Gen-0 256-bit character sets
  /// (immutable after freeze).
  cpp::unique_ptr<ByteSet[]> byte_sets;
  size_t byte_set_capacity = 0;
  size_t byte_set_count = 0;
  size_t base_byte_set_count = 0;
  /// Separate Gen-1 runtime ByteSet array (freed on reset_to_base_generation).
  cpp::unique_ptr<ByteSet[]> gen1_byte_sets;
  size_t gen1_byte_set_capacity = 0;
  size_t gen1_byte_set_count = 0;

  /// Open-addressing hash table storing ExprIds (0 = empty bucket).
  cpp::unique_ptr<ExprId[]> hashtable;
  size_t hashtable_capacity = 0;

  cpp::span<const ByteSet> active_byte_sets() const {
    return {byte_sets.get(), byte_set_count};
  }

  cpp::span<const ByteSet> active_gen1_byte_sets() const {
    return {gen1_byte_sets.get(), gen1_byte_set_count};
  }

  cpp::span<ExprId> hashtable_slots() {
    return {hashtable.get(), hashtable_capacity};
  }

  /// Maximum number of nodes the current hash table can hold before rehashing.
  constexpr size_t max_hashtable_nodes() const {
    return (hashtable_capacity * MAX_LOAD_NUMERATOR) / MAX_LOAD_DENOMINATOR;
  }

  /// Returns true iff id refers to an interned node in this pool.
  constexpr bool is_valid(ExprId id) const {
    return id != INVALID_EXPR_ID && id <= node_count;
  }

  /// Single choke point mapping a 1-based ExprId to its 2D block/node slot.
  Expr &slot_at(ExprId id) const {
    LIBC_ASSERT(id != INVALID_EXPR_ID && id <= node_count);
    if (!frozen || id <= base_node_count) {
      const size_t idx = static_cast<size_t>(id - 1);
      return blocks[idx / NODES_PER_BLOCK]->nodes[idx % NODES_PER_BLOCK];
    }
    const size_t g1_idx = static_cast<size_t>(id - base_node_count - 1);
    return gen1_blocks[g1_idx / NODES_PER_BLOCK]
        ->nodes[g1_idx % NODES_PER_BLOCK];
  }

  ExprId &find_bucket(cpp::span<ExprId> table, Expr e) const;
  bool ensure_initialized();
  bool allocate_block();
  bool allocate_gen1_block();
  bool grow_hashtable();
  ErrorOr<bool> is_nullable_extended(ExprId id, uint8_t anchor_ctx) const;

  struct ReverseExprIdStack;

  /// Core hash-consing function (Interning).
  ///
  /// Guarantees that for any two identical structural definitions of an Expr,
  /// this function will return the same ExprId. This enables O(1) structural
  /// equality via ID comparison.
  ///
  /// \param e A structural definition (proto-node) to intern.
  /// \returns The ExprId of the unique, stable instance in the arena,
  ///          or REG_ESPACE on failure.
  ErrorOr<ExprId> intern(Expr e);
  ErrorOr<ExprId> intern_concat_node(ExprId l, ExprId r);
  ErrorOr<ExprId> intern_alt_node(ExprId l, ExprId r);
  ErrorOr<ExprId> prepend_alt_node(ExprId head, ExprId tail);
  ErrorOr<ExprId> fold_alt_right(ReverseExprIdStack &items, ExprId tail);
  ErrorOr<ExprId> insert_sorted_no_coalesce(ExprId item, ExprId spine);
  ErrorOr<ExprId>
  splice_into_sorted_spine(ExprId item, ReverseExprIdStack &kept, ExprId tail);
  ErrorOr<ExprId> coalesce_into_spine(ExprId item, ExprId spine);
  ErrorOr<ExprId> insert_into_spine(ExprId item, ExprId spine);

public:
  /// The maximum number of nodes allowed in the pool during forward pattern
  /// compilation.
  static constexpr size_t MAX_NODE_LIMIT = 10000;
  /// Maximum runtime Generation-1 nodes allowed before triggering an in-place
  /// zero-allocation topological flush.
  static constexpr size_t RUNTIME_FLUSH_THRESHOLD = 1024;
  /// Maximum distinct multi-bit ByteSets interned across Gen-0 and Gen-1
  /// (32 KiB max table footprint and bounded linear deduplication).
  static constexpr size_t MAX_BYTE_SETS = 1024;
  static_assert(MAX_NODE_LIMIT * 2 < UINT32_MAX,
                "Node limits must fit in 32-bit ExprId");
  static_assert(MAX_BYTE_SETS < UINT32_MAX,
                "MAX_BYTE_SETS must fit in 32-bit byte_set_id");

  constexpr ExprPool() = default;
  // The implicit move operations would move the arrays, but copy their sizes,
  // leaving the source pool in an inconsistent state.
  ExprPool(ExprPool &&) = delete;
  ExprPool &operator=(ExprPool &&) = delete;

  /// Grants an additional compile-time node allowance for reverse_expr() so
  /// building reversed_root does not halve forward pattern capacity.
  void grant_reverse_allowance() {
    LIBC_ASSERT(!frozen);
    if (node_count <= MAX_NODE_LIMIT)
      node_limit = MAX_NODE_LIMIT + static_cast<size_t>(node_count);
  }

  /// Freezes all currently interned nodes and ByteSets as immutable Gen-0.
  /// Subsequent interning allocates exclusively into Gen-1 storage so Gen-0
  /// can be read lock-free by Antimirov NFA fallback.
  [[nodiscard]] bool freeze_compile_generation() {
    if (frozen)
      return true;
    if (!ensure_initialized())
      return false;
    frozen = true;
    base_node_count = node_count;
    base_byte_set_count = byte_set_count;
    if (node_limit > MAX_NODE_LIMIT) {
      const size_t with_headroom =
          static_cast<size_t>(base_node_count) + RUNTIME_FLUSH_THRESHOLD;
      node_limit =
          (with_headroom > MAX_NODE_LIMIT) ? with_headroom : MAX_NODE_LIMIT;
    }
    return true;
  }

  bool is_frozen() const { return frozen; }
  ExprId base_size() const { return base_node_count; }
  size_t base_byte_set_size() const { return base_byte_set_count; }
  size_t max_nodes() const { return node_limit; }

  /// Returns true when runtime Gen-1 nodes reached RUNTIME_FLUSH_THRESHOLD or
  /// the pool's node_limit (and Gen-0 left runtime headroom).
  bool should_flush() const {
    if (!frozen || static_cast<size_t>(base_node_count) >= node_limit)
      return false;
    return static_cast<size_t>(node_count - base_node_count) >=
               RUNTIME_FLUSH_THRESHOLD ||
           static_cast<size_t>(node_count) >= node_limit;
  }

  /// Zero-allocation in-place topological compaction of Gen-1 nodes reachable
  /// from roots, updating roots in place and releasing unused Gen-1 blocks.
  void flush_runtime_generation(cpp::span<ExprId> roots);

  /// Zero-allocation reset discarding all Gen-1 runtime nodes and ByteSets and
  /// restoring the hash table to Gen-0 so hostile inputs never poison the pool.
  void reset_to_base_generation();

  /// Returns true iff id is an interned node or one of the two constant empty
  /// sentinels (EMPTY_SET_ID / EMPTY_STR_ID) usable before lazy init.
  constexpr bool is_valid_input(ExprId id) const {
    return is_valid(id) || id == EMPTY_SET_ID || id == EMPTY_STR_ID;
  }

  /// Resolves an ExprId to a value copy of its 16-byte Expr node.
  Expr get(ExprId id) const {
    if (LIBC_LIKELY(is_valid(id)))
      return slot_at(id);
    if (id == EMPTY_STR_ID)
      return Expr::make_empty_str();
    LIBC_ASSERT(id == EMPTY_SET_ID);
    return Expr::make_empty_set();
  }

  /// Lock-free read of an immutable Gen-0 AST node (never touches Gen-1 state).
  Expr get_base(ExprId id) const {
    if (id == EMPTY_STR_ID)
      return Expr::make_empty_str();
    if (id == EMPTY_SET_ID)
      return Expr::make_empty_set();
    LIBC_ASSERT(frozen && id != INVALID_EXPR_ID && id <= base_node_count);
    const size_t idx = static_cast<size_t>(id - 1);
    return blocks[idx / NODES_PER_BLOCK]->nodes[idx % NODES_PER_BLOCK];
  }

  /// Resolves a ByteSet index to its 256-bit character set.
  const ByteSet &get_byte_set(uint32_t id) const {
    if (!frozen || id < base_byte_set_count) {
      if (LIBC_LIKELY(id < byte_set_count))
        return byte_sets[id];
    } else {
      const size_t g1_idx = static_cast<size_t>(id) - base_byte_set_count;
      if (LIBC_LIKELY(g1_idx < gen1_byte_set_count))
        return gen1_byte_sets[g1_idx];
    }
    LIBC_ASSERT(false);
    static constexpr ByteSet EMPTY_BYTE_SET{};
    return EMPTY_BYTE_SET;
  }

  /// Lock-free read of an immutable Gen-0 ByteSet (never touches Gen-1 state).
  const ByteSet &get_base_byte_set(uint32_t id) const {
    LIBC_ASSERT(frozen && id < base_byte_set_count);
    return byte_sets[id];
  }

  /// Evaluates whether id can match the empty string at a boundary position
  /// with the given active AnchorKind bitmask.  Uses the 4-bit nullable_mask
  /// fast path in O(1) whenever no extended word/buffer anchors affect
  /// nullability; returns Error(REG_ESPACE) on heap OOM during extended anchor
  /// evaluation.
  ErrorOr<bool> is_nullable(ExprId id, uint8_t anchor_ctx) const {
    const Expr e = get(id);
    if (LIBC_UNLIKELY(e.has_extended_anchors))
      return is_nullable_extended(id, anchor_ctx);
    return ((e.nullable_mask >> (anchor_ctx & BASIC_ANCHORS_MASK)) &
            NULLABLE_NO_ANCHORS) != 0;
  }

  /// Returns the number of unique AST nodes currently interned in this pool.
  size_t size() const { return node_count; }

  /// Returns the number of unique multi-bit ByteSets interned in this pool.
  size_t num_byte_sets() const { return byte_set_count + gen1_byte_set_count; }

  /// Returns the current heap bytes allocated by this pool.
  size_t allocated_bytes() const {
    return ((block_count + gen1_block_count) * sizeof(Block)) +
           ((block_capacity + gen1_block_capacity) *
            sizeof(cpp::unique_ptr<Block>)) +
           (hashtable_capacity * sizeof(ExprId)) +
           ((byte_set_capacity + gen1_byte_set_capacity) * sizeof(ByteSet));
  }

  // TODO: Use fluent interface (and_then, transform) for these factories once
  // implemented in ErrorOr / cpp::expected.

  /// Returns an EmptySet node.
  ErrorOr<ExprId> empty_set();
  /// Returns an EmptyStr node.
  ErrorOr<ExprId> empty_str();
  /// Creates or returns an existing Literal node for the given byte.
  ErrorOr<ExprId> make_lit(uint8_t c);
  /// Creates or returns an existing Literal node matching either c1 or c2.
  ErrorOr<ExprId> make_case_lit(uint8_t c1, uint8_t c2);
  /// Creates or returns an existing Anchor node for the given AnchorKind mask.
  ErrorOr<ExprId> make_anchor(uint8_t mask);
  /// Creates or returns an existing node for the given 256-bit character set.
  ErrorOr<ExprId> make_byte_set(const ByteSet &bs);
  /// Creates or returns a normalized Kleene star node (body*).
  ErrorOr<ExprId> make_star(ExprId body);
  /// Creates or returns a normalized Repeat node (body{min,max}).
  ErrorOr<ExprId> make_repeat(ExprId body, uint16_t min, uint16_t max);
  /// Creates or returns a right-associated Concatenation node (l . r).
  ErrorOr<ExprId> make_concat(ExprId l, ExprId r);
  /// Creates or returns a canonical deduplicated Alternation node (l | r).
  ErrorOr<ExprId> make_alt(ExprId l, ExprId r);
};

} // namespace regex
} // namespace LIBC_NAMESPACE_DECL

#endif // LLVM_LIBC_SRC___SUPPORT_REGEX_REGEX_EXPR_POOL_H
