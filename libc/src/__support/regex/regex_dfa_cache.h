//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
///
/// \file
/// Byte equivalence classes and dense lazy premultiplied DFA transition cache.
///
//===----------------------------------------------------------------------===//

#ifndef LLVM_LIBC_SRC___SUPPORT_REGEX_REGEX_DFA_CACHE_H
#define LLVM_LIBC_SRC___SUPPORT_REGEX_REGEX_DFA_CACHE_H

#include "hdr/regex_macros.h"
#include "hdr/stdint_proxy.h"
#include "hdr/types/size_t.h"
#include "src/__support/CPP/algorithm.h"
#include "src/__support/CPP/array.h"
#include "src/__support/CPP/unique_ptr.h"
#include "src/__support/checked_ptr.h"
#include "src/__support/libc_assert.h"
#include "src/__support/macros/attributes.h"
#include "src/__support/macros/config.h"
#include "src/__support/math_extras.h"
#include "src/__support/regex/regex_ast.h"
#include "src/__support/regex/regex_expr_pool.h"

namespace LIBC_NAMESPACE_DECL {
namespace regex {

/// Dense lazy premultiplied DFA transition cache with alphabet equivalence
/// class compression (Owens-Reppy-Turon 2009, RE2 2010, regex-automata layout).
///
/// Allocated lazily on first regexec() so regcomp() stays compact.  Each
/// cached state stores a compact row of num_classes uint16_t transition cells
/// whose low 13 bits are the premultiplied row offset (state_id * num_classes)
/// and whose high 3 bits encode MATCH_BIT, DEAD_BIT, and SELF_LOOP_ACCEL_BIT.
class DFACache {
public:
  using CellType = uint16_t;
  static constexpr size_t ALPHABET_SIZE = 256;
  static constexpr size_t INITIAL_DFA_STATES = 16;
  static constexpr size_t MAX_DFA_STATES = 512;
  static constexpr size_t MAX_TRANSITION_CELLS = 8192; // 16 KiB of uint16_t

  static constexpr uint16_t UNCOMPUTED = 0;
  static constexpr uint16_t MATCH_BIT = 0x8000;
  static constexpr uint16_t DEAD_BIT = 0x4000;
  static constexpr uint16_t SELF_LOOP_ACCEL_BIT = 0x2000;
  static constexpr uint16_t OFFSET_MASK = 0x1FFF;
  static_assert(MAX_TRANSITION_CELLS - 1 == OFFSET_MASK,
                "All transition offsets must fit in OFFSET_MASK");

  enum class Mode : uint8_t {
    Anchored = 0,
    UnanchoredFwd = 1,
    UnanchoredRev = 2,
    UnanchoredFwdBol = 3,
  };

private:
  static constexpr uint8_t FLAG_UNIVERSAL_STAR = 1u << 0;
  static constexpr uint8_t FLAG_ACCEL_SINGLE_BYTE = 1u << 1;
  static constexpr uint8_t FLAG_EOL_NULLABLE = 1u << 2;

  struct StateDesc {
    ExprId expr = INVALID_EXPR_ID;
    uint16_t tagged_offset = 0;
    uint16_t filled_classes = 0;
    uint8_t mode = 0;
    uint8_t flags = 0;
    uint8_t accel_exit_byte = 0;
    uint8_t pad = 0;
  };
  static_assert(sizeof(StateDesc) == 12);

  cpp::array<uint8_t, ALPHABET_SIZE> bytemap{};
  cpp::unique_ptr<StateDesc[]> states;
  cpp::unique_ptr<CellType[]> transitions;
  cpp::unique_ptr<uint16_t[]> state_ht;
  uint32_t gen = 1;
  uint16_t num_classes = 0;
  uint16_t max_states = 0;
  uint16_t state_count = 1;
  uint16_t state_cap = 0;
  uint16_t ht_cap = 0;
  uint8_t used_anchors = 0;
  bool initialized = false;

  static uint32_t hash_key(ExprId expr, Mode mode) {
    uint32_t h = expr ^ (static_cast<uint32_t>(mode) * 0x9E3779B9u);
    h ^= h >> 16;
    h *= 0x85EBCA6Bu;
    h ^= h >> 13;
    return h;
  }

  // Exact partition refinement using 64 B of stack (two 256-bit masks) and at
  // most 255 total splits across the entire Gen-0 scan.
  void refine_by_set(const ByteSet &bs) {
    if (num_classes >= ALPHABET_SIZE)
      return;
    ByteSet has_in;
    ByteSet has_out;
    for (size_t b = 0; b < ALPHABET_SIZE; ++b) {
      if (bs.test(b))
        has_in.set(bytemap[b]);
      else
        has_out.set(bytemap[b]);
    }
    const uint16_t old_n = num_classes;
    for (uint16_t c = 0; c < old_n; ++c) {
      if (has_in.test(c) && has_out.test(c)) {
        const uint8_t new_c = static_cast<uint8_t>(num_classes);
        ++num_classes;
        for (size_t b = 0; b < ALPHABET_SIZE; ++b) {
          if (bytemap[b] == c && bs.test(b))
            bytemap[b] = new_c;
        }
      }
    }
  }

  void compute_byte_classes(const ExprPool &pool, int cflags) {
    for (size_t b = 0; b < ALPHABET_SIZE; ++b)
      bytemap[b] = 0;
    num_classes = 1;
    used_anchors = 0;

    const ExprId base_n = pool.base_size();
    for (ExprId id = 1; id <= base_n; ++id) {
      const Expr e = pool.get_base(id);
      if (e.kind == ExprKind::Literal) {
        ByteSet bs;
        bs.set(e.lit.lo);
        bs.set(e.lit.hi);
        refine_by_set(bs);
      } else if (e.kind == ExprKind::Anchor) {
        used_anchors |= e.anchor_mask;
      }
    }

    const size_t n_sets = pool.base_byte_set_size();
    for (size_t i = 0; i < n_sets; ++i)
      refine_by_set(pool.get_base_byte_set(static_cast<uint32_t>(i)));

    if ((cflags & REG_NEWLINE) != 0) {
      ByteSet nl;
      nl.set(static_cast<uint8_t>('\n'));
      refine_by_set(nl);
    }
    if ((used_anchors & (ANCHOR_BOW | ANCHOR_EOW | ANCHOR_WB | ANCHOR_NWB)) !=
        0) {
      ByteSet word;
      for (size_t b = 0; b < ALPHABET_SIZE; ++b)
        if (is_word_byte(static_cast<uint8_t>(b)))
          word.set(b);
      refine_by_set(word);
    }
  }

  bool allocate_tables(uint16_t new_cap) {
    LIBC_ASSERT(new_cap >= 2 && new_cap <= max_states);
    size_t new_cells = 0;
    if (mul_overflow(static_cast<size_t>(new_cap),
                     static_cast<size_t>(num_classes), new_cells) ||
        new_cells > MAX_TRANSITION_CELLS)
      return false;

    uint16_t new_ht_cap = 32;
    while (new_ht_cap < static_cast<uint16_t>(new_cap * 2))
      new_ht_cap = static_cast<uint16_t>(new_ht_cap * 2);

    auto new_states = make_unique<StateDesc[]>(new_cap);
    if (!new_states)
      return false;
    auto new_trans = make_unique<CellType[]>(new_cells);
    if (!new_trans)
      return false;
    auto new_ht = make_unique<uint16_t[]>(new_ht_cap);
    if (!new_ht)
      return false;

    if (state_cap > 0) {
      for (uint16_t i = 0; i < state_count; ++i)
        new_states[i] = states[i];
      const size_t old_cells =
          static_cast<size_t>(state_count) * static_cast<size_t>(num_classes);
      for (size_t i = 0; i < old_cells; ++i)
        new_trans[i] = transitions[i];
      const uint16_t mask = static_cast<uint16_t>(new_ht_cap - 1);
      for (uint16_t id = 1; id < state_count; ++id) {
        uint16_t slot = static_cast<uint16_t>(
            hash_key(new_states[id].expr,
                     static_cast<Mode>(new_states[id].mode)) &
            mask);
        while (new_ht[slot] != 0)
          slot = static_cast<uint16_t>((slot + 1) & mask);
        new_ht[slot] = id;
      }
    }

    states = new_states.take_unique();
    transitions = new_trans.take_unique();
    state_ht = new_ht.take_unique();
    state_cap = new_cap;
    ht_cap = new_ht_cap;
    return true;
  }

public:
  constexpr DFACache() = default;
  DFACache(DFACache &&) = delete;
  DFACache &operator=(DFACache &&) = delete;

  /// Computes byte equivalence classes from immutable Gen-0 AST and allocates
  /// the initial compact transition table.  max_cells bounds total transition
  /// cells (clamped to MAX_TRANSITION_CELLS for uint16_t cells).
  [[nodiscard]] bool init(const ExprPool &pool, int cflags,
                          size_t max_cells = MAX_TRANSITION_CELLS) {
    if (initialized)
      return true;
    if (!pool.is_frozen())
      return false;
    compute_byte_classes(pool, cflags);
    LIBC_ASSERT(num_classes >= 1 && num_classes <= ALPHABET_SIZE);
    const size_t cell_budget = cpp::min<size_t>(max_cells, MAX_TRANSITION_CELLS);
    max_states = static_cast<uint16_t>(
        cpp::min<size_t>(MAX_DFA_STATES, cell_budget / num_classes));
    if (max_states < 2)
      return false;
    const uint16_t init_cap =
        static_cast<uint16_t>(cpp::min<size_t>(INITIAL_DFA_STATES, max_states));
    if (!allocate_tables(init_cap))
      return false;
    state_count = 1;
    initialized = true;
    return true;
  }

  bool is_initialized() const { return initialized; }
  bool is_full() const { return state_count >= max_states; }
  uint32_t generation() const { return gen; }
  uint16_t class_count() const { return num_classes; }
  uint8_t byte_class(uint8_t c) const { return bytemap[c]; }
  uint8_t anchor_mask() const { return used_anchors; }
  uint16_t cached_states() const {
    return static_cast<uint16_t>(state_count - 1);
  }

  /// Zero-allocation flush clearing all cached states and transitions.
  void flush() {
    if (!initialized)
      return;
    const size_t cells =
        static_cast<size_t>(state_count) * static_cast<size_t>(num_classes);
    for (size_t i = 0; i < cells; ++i)
      transitions[i] = UNCOMPUTED;
    for (uint16_t i = 0; i < ht_cap; ++i)
      state_ht[i] = 0;
    state_count = 1;
    ++gen;
  }

  /// Looks up a cached state by (expr, mode), returning its tagged
  /// premultiplied offset or UNCOMPUTED (0) on miss.
  uint16_t lookup(ExprId expr, Mode mode) const {
    LIBC_ASSERT(initialized);
    const uint16_t mask = static_cast<uint16_t>(ht_cap - 1);
    uint16_t slot = static_cast<uint16_t>(hash_key(expr, mode) & mask);
    while (true) {
      const uint16_t id = state_ht[slot];
      if (id == 0)
        return UNCOMPUTED;
      const StateDesc &d = states[id];
      if (d.expr == expr && d.mode == static_cast<uint8_t>(mode))
        return d.tagged_offset;
      slot = static_cast<uint16_t>((slot + 1) & mask);
    }
  }

  /// Looks up or inserts (expr, mode), growing up to max_states.  Returns
  /// UNCOMPUTED (0) if the cache is full (caller should flush() and retry) or
  /// if table growth fails under OOM.
  uint16_t insert(ExprId expr, Mode mode, bool is_match, bool is_dead,
                  bool is_univ_star = false, bool is_single_byte_accel = false,
                  uint8_t accel_byte = 0, bool is_eol_null = false) {
    LIBC_ASSERT(initialized);
    const uint16_t existing = lookup(expr, mode);
    if (existing != UNCOMPUTED)
      return existing;
    if (state_count >= max_states)
      return UNCOMPUTED;
    if (state_count == state_cap) {
      const uint16_t next_cap = static_cast<uint16_t>(
          cpp::min<size_t>(static_cast<size_t>(state_cap) * 2, max_states));
      if (!allocate_tables(next_cap))
        return UNCOMPUTED;
    }

    const uint16_t id = state_count;
    ++state_count;
    const uint16_t offset = static_cast<uint16_t>(id * num_classes);
    LIBC_ASSERT(offset >= 1 && offset <= OFFSET_MASK);
    uint16_t tagged = offset;
    if (is_match)
      tagged |= MATCH_BIT;
    if (is_dead)
      tagged |= DEAD_BIT;
    const bool enable_accel = is_single_byte_accel && !is_match && !is_dead &&
                              mode != Mode::UnanchoredRev &&
                              mode != Mode::UnanchoredFwdBol;
    if (enable_accel)
      tagged |= SELF_LOOP_ACCEL_BIT;

    StateDesc &d = states[id];
    d.expr = expr;
    d.tagged_offset = tagged;
    d.filled_classes = 0;
    d.mode = static_cast<uint8_t>(mode);
    d.flags = static_cast<uint8_t>((is_univ_star ? FLAG_UNIVERSAL_STAR : 0) |
                                   (enable_accel ? FLAG_ACCEL_SINGLE_BYTE : 0) |
                                   (is_eol_null ? FLAG_EOL_NULLABLE : 0));
    d.accel_exit_byte = enable_accel ? accel_byte : 0;

    // Clear the newly allocated row (may hold zeros already, ensure clean).
    for (uint16_t c = 0; c < num_classes; ++c)
      transitions[static_cast<size_t>(offset) + c] = UNCOMPUTED;

    const uint16_t mask = static_cast<uint16_t>(ht_cap - 1);
    uint16_t slot = static_cast<uint16_t>(hash_key(expr, mode) & mask);
    while (state_ht[slot] != 0)
      slot = static_cast<uint16_t>((slot + 1) & mask);
    state_ht[slot] = id;
    return tagged;
  }

  /// Single premultiplied indexed transition lookup (hot inner loop).
  LIBC_INLINE uint16_t step(uint16_t offset, uint8_t c) const {
    LIBC_ASSERT(initialized && offset >= num_classes && offset <= OFFSET_MASK);
    return transitions[static_cast<size_t>(offset) + bytemap[c]];
  }

  /// Populates transition (from_offset, byte_class(c)) -> to_tagged.
  /// When a non-matching, non-dead row becomes fully populated and self-loops
  /// on 255 bytes with exactly one exit byte, promotes the state with
  /// SELF_LOOP_ACCEL_BIT for SIMD find_first_character acceleration.
  void set_transition(uint16_t from_offset, uint8_t c, uint16_t to_tagged) {
    LIBC_ASSERT(initialized && from_offset >= num_classes &&
                from_offset <= OFFSET_MASK);
    const size_t idx = static_cast<size_t>(from_offset) + bytemap[c];
    const bool was_empty = (transitions[idx] == UNCOMPUTED);
    transitions[idx] = to_tagged;
    if (!was_empty)
      return;
    const uint16_t id = static_cast<uint16_t>(from_offset / num_classes);
    StateDesc &d = states[id];
    ++d.filled_classes;
    if (d.filled_classes != num_classes ||
        (d.tagged_offset & (MATCH_BIT | DEAD_BIT | SELF_LOOP_ACCEL_BIT)) != 0 ||
        d.mode == static_cast<uint8_t>(Mode::UnanchoredRev) ||
        d.mode == static_cast<uint8_t>(Mode::UnanchoredFwdBol))
      return;
    // Check if exactly one equivalence class exits from_offset, and whether
    // that class contains exactly one byte value.
    uint16_t exit_cls = ALPHABET_SIZE;
    for (uint16_t cls = 0; cls < num_classes; ++cls) {
      const uint16_t dst =
          transitions[static_cast<size_t>(from_offset) + cls] & OFFSET_MASK;
      if (dst != from_offset) {
        if (exit_cls != ALPHABET_SIZE)
          return; // More than one exit class.
        exit_cls = cls;
      }
    }
    if (exit_cls == ALPHABET_SIZE)
      return; // Dead self-loop.
    uint16_t exit_byte = ALPHABET_SIZE;
    for (size_t b = 0; b < ALPHABET_SIZE; ++b) {
      if (bytemap[b] == exit_cls) {
        if (exit_byte != ALPHABET_SIZE)
          return; // More than one exit byte.
        exit_byte = static_cast<uint16_t>(b);
      }
    }
    if (exit_byte == ALPHABET_SIZE)
      return;
    d.flags |= FLAG_ACCEL_SINGLE_BYTE;
    d.accel_exit_byte = static_cast<uint8_t>(exit_byte);
    d.tagged_offset |= SELF_LOOP_ACCEL_BIT;
    // Retroactively tag existing transitions pointing to from_offset.
    const size_t total_cells =
        static_cast<size_t>(state_count) * static_cast<size_t>(num_classes);
    for (size_t i = num_classes; i < total_cells; ++i) {
      const uint16_t cell = transitions[i];
      if (cell != UNCOMPUTED && (cell & OFFSET_MASK) == from_offset)
        transitions[i] = static_cast<uint16_t>(cell | SELF_LOOP_ACCEL_BIT);
    }
  }

  /// Returns true iff offset has been promoted for single-byte SIMD skip-ahead.
  bool has_single_byte_accel(uint16_t offset) const {
    LIBC_ASSERT(initialized && offset >= num_classes && offset <= OFFSET_MASK);
    const uint16_t id = static_cast<uint16_t>(offset / num_classes);
    LIBC_ASSERT(id >= 1 && id < state_count);
    return (states[id].flags & FLAG_ACCEL_SINGLE_BYTE) != 0;
  }

  /// Returns the single exit byte for a SELF_LOOP_ACCEL_BIT state.
  uint8_t accel_exit_byte_at(uint16_t offset) const {
    LIBC_ASSERT(initialized && offset >= num_classes && offset <= OFFSET_MASK);
    const uint16_t id = static_cast<uint16_t>(offset / num_classes);
    LIBC_ASSERT(id >= 1 && id < state_count);
    return states[id].accel_exit_byte;
  }

  /// Resolves a premultiplied row offset back to its ExprId (cold path only).
  ExprId expr_at(uint16_t offset) const {
    LIBC_ASSERT(initialized && offset >= num_classes && offset <= OFFSET_MASK);
    const uint16_t id = static_cast<uint16_t>(offset / num_classes);
    LIBC_ASSERT(id >= 1 && id < state_count);
    return states[id].expr;
  }

  /// Returns true iff the state at offset is nullable under ANCHOR_EOL.
  LIBC_INLINE bool is_eol_nullable_at(uint16_t offset) const {
    LIBC_ASSERT(initialized && offset >= num_classes && offset <= OFFSET_MASK);
    const uint16_t id = static_cast<uint16_t>(offset / num_classes);
    LIBC_ASSERT(id >= 1 && id < state_count);
    return (states[id].flags & FLAG_EOL_NULLABLE) != 0;
  }

  /// Returns true iff the state at offset is universal Star(all-256-bytes).
  bool is_universal_star_at(uint16_t offset) const {
    LIBC_ASSERT(initialized && offset >= num_classes && offset <= OFFSET_MASK);
    const uint16_t id = static_cast<uint16_t>(offset / num_classes);
    LIBC_ASSERT(id >= 1 && id < state_count);
    return (states[id].flags & FLAG_UNIVERSAL_STAR) != 0;
  }
};

} // namespace regex
} // namespace LIBC_NAMESPACE_DECL

#endif // LLVM_LIBC_SRC___SUPPORT_REGEX_REGEX_DFA_CACHE_H
