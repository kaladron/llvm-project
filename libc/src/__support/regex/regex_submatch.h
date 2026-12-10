//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
///
/// \file
/// Parse tree and span-restricted POSIX submatch extraction interface.
///
//===----------------------------------------------------------------------===//

#ifndef LLVM_LIBC_SRC___SUPPORT_REGEX_REGEX_SUBMATCH_H
#define LLVM_LIBC_SRC___SUPPORT_REGEX_REGEX_SUBMATCH_H

#include "hdr/stdint_proxy.h"
#include "hdr/types/regmatch_t.h"
#include "hdr/types/regoff_t.h"
#include "hdr/types/size_t.h"
#include "src/__support/CPP/span.h"
#include "src/__support/CPP/string_view.h"
#include "src/__support/CPP/unique_ptr.h"
#include "src/__support/error_or.h"
#include "src/__support/libc_assert.h"
#include "src/__support/macros/config.h"
#include "src/__support/regex/regex_ast.h"
#include "src/__support/regex/regex_expr_pool.h"

namespace LIBC_NAMESPACE_DECL {
namespace regex {

/// Index of a node inside SubmatchTree.
using SubmatchId = uint32_t;
inline constexpr SubmatchId INVALID_SUBMATCH_ID = UINT32_MAX;

/// Sentinel fixed_len indicating a variable-length or group-branching subtree.
inline constexpr uint16_t VARIABLE_LEN = 0xFFFF;

/// Kind of node in the un-normalised submatch parse tree.
enum class SubmatchKind : uint8_t {
  EmptySet,
  EmptyStr,
  Literal,
  ByteSet,
  Anchor,
  BackRef,
  Concat,
  Alt,
  Repeat,
  Group,
};

/// A 16-byte node in the immutable Gen-0 submatch parse tree.
struct SubmatchNode {
  static constexpr uint8_t FLAG_CAN_MATCH_EMPTY = 1u << 0;
  static constexpr uint8_t FLAG_HAS_BACKREF = 1u << 1;

  SubmatchKind kind = SubmatchKind::EmptyStr;
  uint8_t flags = 0;
  uint16_t fixed_len = VARIABLE_LEN;
  /// 1-based inclusive range of capturing groups inside this subtree (0 if
  /// none), allowing O(k) range resets on skipped branches and loop re-entry.
  uint16_t group_first = 0;
  uint16_t group_last = 0;
  /// Primary payload: left / body / byte_set_id / (lo | hi<<8) / anchor_mask /
  /// backref group_id.
  uint32_t a = 0;
  /// Secondary payload: right / (min | max<<16) / 1-based group_id.
  uint32_t b = 0;

  constexpr bool can_match_empty() const {
    return (flags & FLAG_CAN_MATCH_EMPTY) != 0;
  }
  constexpr bool has_backrefs() const {
    return (flags & FLAG_HAS_BACKREF) != 0;
  }
  constexpr bool has_groups() const { return group_first != 0; }
  constexpr uint8_t lit_lo() const { return static_cast<uint8_t>(a & 0xFFu); }
  constexpr uint8_t lit_hi() const {
    return static_cast<uint8_t>((a >> 8) & 0xFFu);
  }
  constexpr uint16_t rep_min() const {
    return static_cast<uint16_t>(b & 0xFFFFu);
  }
  constexpr uint16_t rep_max() const {
    return static_cast<uint16_t>((b >> 16) & 0xFFFFu);
  }
};
static_assert(sizeof(SubmatchNode) == 16, "SubmatchNode must remain 16 bytes");

/// Opaque cached span-independent submatch NFA owned by SubmatchTree.
struct CachedSubmatchNFA;

/// Immutable parse tree preserving group boundaries, left-associative
/// concatenation, repetition bounds, and backreferences.  Built when subgroup
/// capture may be requested or when a pattern contains live backreferences
/// (even under REG_NOSUB).
class SubmatchTree {
  cpp::unique_ptr<SubmatchNode[]> nodes;
  size_t node_count = 0;
  size_t node_capacity = 0;
  // Immutable Gen-0 copy of ByteSets referenced by SubmatchKind::ByteSet nodes
  // so lock-free submatch extraction never reads ExprPool::byte_sets while a
  // concurrent regexec thread may reallocate ExprPool::byte_sets.
  cpp::unique_ptr<ByteSet[]> byte_sets;
  size_t byte_set_count = 0;
  size_t byte_set_capacity = 0;
  SubmatchId root_id = INVALID_SUBMATCH_ID;
  size_t nsub = 0;
  // Lazily compiled span-independent NFA cached on first subgroup regexec
  // (pointer read/written under RegexInternal::lock; immutable pointee read
  // lock-free).  A single failed compilation attempt (uncacheable pattern or
  // transient OOM) sets nfa_cache_attempted so subsequent calls fall back
  // directly to span-clamped temporary compilation without retrying.
  CachedSubmatchNFA *cached_nfa = nullptr;
  bool nfa_cache_attempted = false;

  ErrorOr<SubmatchId> add_node(SubmatchNode node);
  ErrorOr<uint32_t> intern_byte_set(const ByteSet &bs);

public:
  /// Maximum capturing groups allowed when REG_NOSUB is not set.
  static constexpr size_t MAX_SUBEXPRS = 1024;
  /// Maximum parse-tree nodes allowed in SubmatchTree.
  static constexpr size_t MAX_NODES = 16384;

  constexpr SubmatchTree() = default;
  ~SubmatchTree();
  SubmatchTree(SubmatchTree &&) = delete;
  SubmatchTree &operator=(SubmatchTree &&) = delete;

  bool is_nfa_cache_attempted() const { return nfa_cache_attempted; }
  const CachedSubmatchNFA *get_cached_nfa() const { return cached_nfa; }
  void set_cached_nfa(CachedSubmatchNFA *nfa);

  size_t size() const { return node_count; }
  size_t num_groups() const { return nsub; }
  SubmatchId root() const { return root_id; }
  bool has_backrefs() const {
    return root_id != INVALID_SUBMATCH_ID && get(root_id).has_backrefs();
  }
  void set_root(SubmatchId id, size_t total_groups) {
    root_id = id;
    nsub = total_groups;
  }

  const SubmatchNode &get(SubmatchId id) const {
    LIBC_ASSERT(id < node_count);
    return nodes[id];
  }

  const ByteSet &get_byte_set(uint32_t id) const {
    LIBC_ASSERT(id < byte_set_count);
    return byte_sets[id];
  }

  ErrorOr<SubmatchId> make_empty_str();
  ErrorOr<SubmatchId> make_leaf_from_expr(ExprId id, const ExprPool &pool);
  ErrorOr<SubmatchId> make_backref(uint16_t group_id);
  ErrorOr<SubmatchId> make_concat(SubmatchId left, SubmatchId right);
  ErrorOr<SubmatchId> make_alt(SubmatchId left, SubmatchId right);
  ErrorOr<SubmatchId> make_repeat(SubmatchId body, uint16_t min, uint16_t max);
  ErrorOr<SubmatchId> make_group(uint16_t group_id, SubmatchId body);
};

/// Compiles a span-independent SubmatchNFA for caching across regexec calls.
/// Returns nullptr if the pattern is fixed-length or exceeds MAX_NFA_STATES
/// when unclamped (in which case extract_submatches falls back to span-clamped
/// compilation).
CachedSubmatchNFA *compile_cached_submatch_nfa(const SubmatchTree &tree);

/// Destroys a CachedSubmatchNFA allocated by compile_cached_submatch_nfa.
void destroy_cached_submatch_nfa(CachedSubmatchNFA *nfa);

/// Populates pmatch[1 .. min(pmatch.size() - 1, tree.num_groups())] with
/// POSIX leftmost-longest / Okui-Suzuki subexpression offsets for the already
/// confirmed whole-match slice [span.start, span.end) within input.
///
/// Self-contained and lock-free: reads only immutable Gen-0 SubmatchTree data
/// (and optional immutable cached_nfa) and allocates bounded caller-local
/// scratch buffers so it can run safely outside any lock on
/// RegexInternal::pool.
MatchResult extract_submatches(const SubmatchTree &tree, cpp::string_view input,
                               MatchSpan span, regoff_t base_offset, int cflags,
                               int eflags, cpp::span<regmatch_t> pmatch,
                               const CachedSubmatchNFA *cached_nfa = nullptr);

} // namespace regex
} // namespace LIBC_NAMESPACE_DECL

#endif // LLVM_LIBC_SRC___SUPPORT_REGEX_REGEX_SUBMATCH_H
