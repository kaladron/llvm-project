//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
///
/// \file
/// Brzozowski derivative evaluation and regular expression matching
/// implementation.
///
//===----------------------------------------------------------------------===//

#include "src/__support/regex/regex_matcher.h"

#include "hdr/regex_macros.h"
#include "hdr/stdint_proxy.h"
#include "hdr/types/size_t.h"
#include "src/__support/CPP/algorithm.h"
#include "src/__support/CPP/array.h"
#include "src/__support/CPP/optional.h"
#include "src/__support/CPP/span.h"
#include "src/__support/CPP/string_view.h"
#include "src/__support/CPP/type_traits.h"
#include "src/__support/CPP/unique_ptr.h"
#include "src/__support/CPP/utility.h"
#include "src/__support/checked_ptr.h"
#include "src/__support/error_or.h"
#include "src/__support/libc_assert.h"
#include "src/__support/macros/attributes.h"
#include "src/__support/macros/config.h"
#include "src/__support/macros/optimization.h"
#include "src/__support/regex/regex_ast.h"
#include "src/__support/regex/regex_dfa_cache.h"
#include "src/__support/regex/regex_expr_pool.h"
#include "src/string/string_utils.h"

namespace LIBC_NAMESPACE_DECL {
namespace regex {

namespace {

// Computes the active AnchorKind bitmask at boundary position pos in input.
constexpr uint8_t ctx_at(cpp::string_view input, size_t pos, int cflags,
                         int eflags) {
  return anchor_ctx_at(input, pos, cflags, eflags);
}

// Swaps directional AnchorKind bits when reversing scan direction:
// BOL <-> EOL, BOW <-> EOW, BUF_BOL <-> BUF_EOL; WB and NWB are symmetric.
constexpr uint8_t swap_anchors(uint8_t mask) {
  return static_cast<uint8_t>(((mask & ANCHOR_BOL) ? ANCHOR_EOL : 0) |
                              ((mask & ANCHOR_EOL) ? ANCHOR_BOL : 0) |
                              ((mask & ANCHOR_BOW) ? ANCHOR_EOW : 0) |
                              ((mask & ANCHOR_EOW) ? ANCHOR_BOW : 0) |
                              (mask & (ANCHOR_WB | ANCHOR_NWB)) |
                              ((mask & ANCHOR_BUF_BOL) ? ANCHOR_BUF_EOL : 0) |
                              ((mask & ANCHOR_BUF_EOL) ? ANCHOR_BUF_BOL : 0));
}

// Computes the active AnchorKind bitmask at pos as a backward scan sees it:
// ctx_at() with ANCHOR_BOL and ANCHOR_EOL swapped.  pos is a forward offset.
constexpr uint8_t rev_ctx_at(cpp::string_view input, size_t pos, int cflags,
                             int eflags) {
  return swap_anchors(ctx_at(input, pos, cflags, eflags));
}

constexpr ByteSet make_all_bytes_set() {
  ByteSet bs;
  bs.flip();
  return bs;
}
constexpr ByteSet ALL_BYTES_SET = make_all_bytes_set();

// Returns true iff id is Star(ByteSet) matching all 256 byte values.  Under
// REG_NEWLINE, '.' omits '\n', so this returns false and find_longest_end()
// steps byte by byte.
bool is_universal_star(ExprId id, const ExprPool &pool) {
  const Expr e = pool.get(id);
  if (e.kind != ExprKind::Star)
    return false;
  const Expr body = pool.get(e.body);
  return body.kind == ExprKind::ByteSet &&
         pool.get_byte_set(body.byte_set_id) == ALL_BYTES_SET;
}

// One parent node whose derivative is still being computed.
// d_left is INVALID_EXPR_ID while the node's first child (left or body) is
// being walked.  When a Concat or Alt finishes its left child and must walk its
// right child next, d_left saves the left-hand term until the right child's
// result arrives and the two are joined with make_alt.
// The default constructor is trivial so make_unique_for_overwrite does not zero
// the heap array.
struct DerivFrame {
  ExprId id;
  ExprId d_left;

  DerivFrame() = default;
  constexpr explicit DerivFrame(ExprId expr_id)
      : id(expr_id), d_left(INVALID_EXPR_ID) {
    LIBC_ASSERT(expr_id != INVALID_EXPR_ID);
  }
};
static_assert(sizeof(DerivFrame) == 8);
static_assert(cpp::is_trivially_constructible<DerivFrame>::value);

// One pending parent node in reverse_expr().
// For Concat, id is the chain root memoised on completion, acc accumulates the
// reversed prefix left-to-right, and tail tracks the remaining suffix so an
// entire right-associated Concat chain reverses in one frame.
// For Alt, acc is INVALID_EXPR_ID while walking left and holds the reversed
// left branch while walking right.
// The default constructor is trivial so make_unique_for_overwrite does not zero
// the heap array.
struct RevFrame {
  ExprId id;
  ExprId acc;
  ExprId tail;

  RevFrame() = default;
  constexpr RevFrame(ExprId expr_id, ExprId initial_acc, ExprId initial_tail)
      : id(expr_id), acc(initial_acc), tail(initial_tail) {
    LIBC_ASSERT(expr_id != INVALID_EXPR_ID);
  }
};
static_assert(sizeof(RevFrame) == 12);
static_assert(cpp::is_trivially_constructible<RevFrame>::value);

// Stack of traversal frames for iterative AST walks.  The first InlineCap
// frames live inside the object; deeper walks move to a heap array that doubles
// in size.  BlockStore is not used because its pop_back() frees a block each
// time depth drops back across a block boundary, and a tree walk crosses that
// boundary repeatedly.  match() and match_span() use one DerivStack for every
// input byte, so a heap array allocated for one byte is reused for the rest.
// TODO: Replace FrameStack with a fallible SmallVector once available in
// src/__support/CPP/.
template <typename Frame, size_t InlineCap,
          size_t MaxCap =
              ExprPool::MAX_NODE_LIMIT * 2 + ExprPool::RUNTIME_FLUSH_THRESHOLD>
class FrameStack {
  static_assert(cpp::is_trivially_constructible<Frame>::value);
  static_assert(InlineCap > 0 && InlineCap < MaxCap);
  static constexpr size_t GROWTH_FACTOR = 2;
  static_assert(MaxCap <= (~size_t(0)) / GROWTH_FACTOR);

  Frame inline_buf[InlineCap];
  cpp::unique_ptr<Frame[]> heap;
  size_t len = 0;
  size_t cap = InlineCap;

  Frame *data() { return heap ? heap.get() : inline_buf; }

  // Moves the frames to a heap array twice the size, capped at MaxCap.
  [[nodiscard]] bool grow() {
    if (cap >= MaxCap)
      return false;
    LIBC_ASSERT(len == cap && cap < MaxCap);
    const size_t new_cap = cpp::min(cap * GROWTH_FACTOR, MaxCap);
    auto next = make_unique_for_overwrite<Frame[]>(new_cap);
    if (!next)
      return false;
    const Frame *src = data();
    for (size_t i = 0; i < len; ++i)
      next[i] = src[i];
    heap = next.take_unique();
    cap = new_cap;
    return true;
  }

public:
  FrameStack() = default;
  // The implicit move operations would move heap while copying len and cap,
  // leaving the source stack in an inconsistent state.
  FrameStack(FrameStack &&) = delete;
  FrameStack &operator=(FrameStack &&) = delete;

  bool empty() const { return len == 0; }
  void clear() { len = 0; }

  Frame &top() {
    LIBC_ASSERT(len > 0);
    return data()[len - 1];
  }

  void pop() {
    LIBC_ASSERT(len > 0);
    --len;
  }

  [[nodiscard]] bool push(Frame frame) {
    if (LIBC_UNLIKELY(len == cap) && !grow())
      return false;
    LIBC_ASSERT(len < cap);
    data()[len] = frame;
    ++len;
    return true;
  }
};

// 8 frames (64 bytes) handle shallow expressions inline without heap growth.
using DerivStack = FrameStack<DerivFrame, 8>;
// A Concat chain needs only one frame, so the inline buffer is 4 frames
// (48 bytes); deeper nesting moves to the heap.
using RevStack = FrameStack<RevFrame, 4>;

// Maximum number of AST nodes reachable in a frozen pool with reverse allowance
// plus Gen-1 runtime headroom.
constexpr size_t MAX_POOL_NODES =
    ExprPool::MAX_NODE_LIMIT * 2 + ExprPool::RUNTIME_FLUSH_THRESHOLD;

// Lazy, generation-tagged per-step memoisation table for derivative_impl()
// (REG-02).  Stays unallocated (0 heap bytes) until a single derivative step
// visits ACTIVATION_THRESHOLD compound nodes, then bounds worst-case step work
// on shared DAGs to O(|DAG|) instead of O(2^depth).
class DerivMemo {
  struct Entry {
    uint16_t gen = 0;
    uint16_t val = 0;
  };
  static_assert(sizeof(Entry) == 4);
  static_assert(MAX_POOL_NODES < UINT16_MAX,
                "DerivMemo::Entry::val requires ExprIds to fit in uint16_t");

  cpp::unique_ptr<Entry[]> entries;
  uint32_t cap = 0;
  uint16_t gen = 1;

public:
  static constexpr size_t ACTIVATION_THRESHOLD = 32;

  DerivMemo() = default;
  DerivMemo(DerivMemo &&) = delete;
  DerivMemo &operator=(DerivMemo &&) = delete;

  bool is_active() const { return cap > 0; }

  void reset_for_step() {
    if (cap == 0)
      return;
    ++gen;
    if (LIBC_UNLIKELY(gen == 0)) {
      for (uint32_t i = 0; i < cap; ++i)
        entries[i] = Entry{};
      gen = 1;
    }
  }

  // Ensures entries covers [0 .. max_id].  Only called before any entry for
  // the current step has been stored, so reallocating with zero-initialised
  // entries discards only stale generations.
  [[nodiscard]] bool ensure_capacity(ExprId max_id) {
    const size_t need = static_cast<size_t>(max_id) + 1;
    if (need <= cap)
      return true;
    LIBC_ASSERT(need <= MAX_POOL_NODES + 1);
    const size_t new_cap = cpp::min(
        (cap == 0) ? need : cpp::max(need, static_cast<size_t>(cap) * 2),
        MAX_POOL_NODES + 1);
    auto next = make_unique<Entry[]>(new_cap);
    if (!next)
      return false;
    entries = next.take_unique();
    cap = static_cast<uint32_t>(new_cap);
    gen = 1;
    return true;
  }

  ExprId lookup(ExprId id) const {
    if (cap == 0)
      return INVALID_EXPR_ID;
    LIBC_ASSERT(id < cap && gen != 0);
    const Entry e = entries[id];
    return (e.gen == gen) ? static_cast<ExprId>(e.val) : INVALID_EXPR_ID;
  }

  void store(ExprId id, ExprId val) {
    if (cap == 0)
      return;
    LIBC_ASSERT(id < cap && gen != 0 && val <= MAX_POOL_NODES);
    entries[id] = {gen, static_cast<uint16_t>(val)};
  }
};

// Computes D_c(root) iteratively in post-order.  stack and memo are passed in
// so callers looping over input bytes reuse heap buffers across steps.
ErrorOr<ExprId> derivative_impl(ExprId root, uint8_t c, ExprPool &pool,
                                uint8_t ctx_before, DerivStack &stack,
                                DerivMemo &memo) {
  if (!pool.is_valid_input(root))
    return Error(REG_BADPAT);

  // Reset len without freeing stack's heap buffer, discarding any frames left
  // by an earlier failed call.
  stack.clear();
  memo.reset_for_step();
  if (memo.is_active() && !memo.ensure_capacity(root))
    return Error(REG_ESPACE);

  size_t visited = 0;
  ExprId cur = root;
  ExprId res = memo.lookup(cur);
  do {
    // Walk down first children until we reach a leaf or a memoised node.
    while (res == INVALID_EXPR_ID) {
      const Expr e = pool.get(cur);
      ExprId next_child = INVALID_EXPR_ID;
      // ExprPool interns children before their parent, so ids shrink on the way
      // down: the walk always reaches a leaf, and the stack never holds more
      // frames than the pool has nodes.
      switch (e.kind) {
      case ExprKind::EmptySet:
      case ExprKind::EmptyStr:
      case ExprKind::Anchor:
        res = EMPTY_SET_ID;
        break;
      case ExprKind::Literal:
        res = (c == e.lit.lo || c == e.lit.hi) ? EMPTY_STR_ID : EMPTY_SET_ID;
        break;
      case ExprKind::ByteSet:
        res = pool.get_byte_set(e.byte_set_id).test(c) ? EMPTY_STR_ID
                                                       : EMPTY_SET_ID;
        break;
      case ExprKind::Concat:
      case ExprKind::Alt:
        LIBC_ASSERT(e.bin.left < cur && e.bin.right < cur);
        next_child = e.bin.left;
        break;
      case ExprKind::Star:
        LIBC_ASSERT(e.body < cur);
        next_child = e.body;
        break;
      case ExprKind::Repeat:
        LIBC_ASSERT(e.rep.body < cur);
        next_child = e.rep.body;
        break;
      }
      if (next_child != INVALID_EXPR_ID) {
        ++visited;
        if (!memo.is_active() && visited == DerivMemo::ACTIVATION_THRESHOLD &&
            !memo.ensure_capacity(root))
          return Error(REG_ESPACE);
        if (!stack.push(DerivFrame(cur)))
          return Error(REG_ESPACE);
        cur = next_child;
        res = memo.lookup(cur);
      }
    }

    // Combine child results back up the stack until a parent needs its right
    // child walked (res is reset to INVALID_EXPR_ID) or the stack empties.
    while (!stack.empty() && res != INVALID_EXPR_ID) {
      DerivFrame &frame = stack.top();
      if (frame.d_left != INVALID_EXPR_ID) {
        // Both children of a binary Concat or Alt finished; union their terms.
        LIBC_ASSERT(pool.get(frame.id).kind == ExprKind::Concat ||
                    pool.get(frame.id).kind == ExprKind::Alt);
        ErrorOr<ExprId> combined = pool.make_alt(frame.d_left, res);
        if (!combined.has_value())
          return combined;
        res = *combined;
      } else {
        // First child finished; either combine now or save the left term and
        // walk the right child.
        const Expr pe = pool.get(frame.id);
        switch (pe.kind) {
        case ExprKind::Concat: {
          // Product Rule:
          // D_c(L . R) = (D_c(L) . R) | (is_nullable(L, ctx_before) ? D_c(R) :
          // Ø)
          ErrorOr<ExprId> lhs = pool.make_concat(res, pe.bin.right);
          if (!lhs.has_value())
            return lhs;
          ErrorOr<bool> left_null = pool.is_nullable(pe.bin.left, ctx_before);
          if (!left_null.has_value())
            return Error(left_null.error());
          if (*left_null) {
            LIBC_ASSERT(*lhs != INVALID_EXPR_ID);
            frame.d_left = *lhs;
            cur = pe.bin.right;
            res = memo.lookup(cur);
            continue;
          }
          res = *lhs;
          break;
        }
        case ExprKind::Alt:
          // Sum Rule: D_c(L | R) = D_c(L) | D_c(R)
          frame.d_left = res;
          cur = pe.bin.right;
          res = memo.lookup(cur);
          continue;
        case ExprKind::Star: {
          // Kleene Rule: D_c(R*) = D_c(R) . R*
          ErrorOr<ExprId> combined = pool.make_concat(res, frame.id);
          if (!combined.has_value())
            return combined;
          res = *combined;
          break;
        }
        case ExprKind::Repeat: {
          // Bounded Repetition Rule:
          // D_c(R{m,n}) = D_c(R) . R{is_nullable(R, ctx_before) ? 0 :
          //                          max(0,m-1), n-1}.
          // When R is nullable at ctx_before (e.g. via '^'), up to m - 1
          // leading copies may match empty before the copy consuming c.
          LIBC_ASSERT(pe.rep.max >= 1 && pe.rep.min <= pe.rep.max);
          if (res != EMPTY_SET_ID) {
            uint16_t next_min = 0;
            if (pe.rep.min > 1) {
              ErrorOr<bool> body_null =
                  pool.is_nullable(pe.rep.body, ctx_before);
              if (!body_null.has_value())
                return Error(body_null.error());
              if (!*body_null)
                next_min = static_cast<uint16_t>(pe.rep.min - 1);
            }
            uint16_t next_max = (pe.rep.max == REPEAT_INF)
                                    ? REPEAT_INF
                                    : static_cast<uint16_t>(pe.rep.max - 1);
            ErrorOr<ExprId> tail =
                pool.make_repeat(pe.rep.body, next_min, next_max);
            if (!tail.has_value())
              return tail;
            ErrorOr<ExprId> combined = pool.make_concat(res, *tail);
            if (!combined.has_value())
              return combined;
            res = *combined;
          }
          break;
        }
        case ExprKind::EmptySet:
        case ExprKind::EmptyStr:
        case ExprKind::Literal:
        case ExprKind::Anchor:
        case ExprKind::ByteSet:
          LIBC_ASSERT(false);
          __builtin_unreachable();
        }
      }
      memo.store(frame.id, res);
      stack.pop();
    }
  } while (res == INVALID_EXPR_ID);
  LIBC_ASSERT(stack.empty() && res != INVALID_EXPR_ID);
  return res;
}

// Reverses a leaf expression directly, or returns INVALID_EXPR_ID for compound
// nodes that require stack traversal.
ErrorOr<ExprId> try_reverse_leaf(ExprId cur, ExprPool &pool) {
  const Expr e = pool.get(cur);
  switch (e.kind) {
  case ExprKind::EmptySet:
  case ExprKind::EmptyStr:
  case ExprKind::Literal:
  case ExprKind::ByteSet:
    return cur;
  case ExprKind::Anchor: {
    const uint8_t swapped = swap_anchors(e.anchor_mask);
    return (swapped == e.anchor_mask) ? cur : pool.make_anchor(swapped);
  }
  case ExprKind::Concat:
  case ExprKind::Alt:
  case ExprKind::Star:
  case ExprKind::Repeat:
    return INVALID_EXPR_ID;
  }
  LIBC_ASSERT(false);
  __builtin_unreachable();
}

// Maximum in-place Gen-1 compactions allowed during a single regexec() before
// resetting Gen-1 and switching to the lock-free Antimirov NFA fallback.
constexpr size_t MAX_GENERATION_FLUSHES = 2;

// Uses hardware-vectorized find_first_character (memchr) to jump pos forward
// to the next occurrence of target within [pos, limit), or limit if absent.
LIBC_INLINE size_t skip_to_byte(cpp::string_view input, size_t pos,
                                size_t limit, uint8_t target) {
  if (pos >= limit)
    return limit;
  const void *hit = internal::find_first_character(
      reinterpret_cast<const unsigned char *>(input.data() + pos), target,
      limit - pos);
  return hit ? static_cast<size_t>(reinterpret_cast<const char *>(hit) -
                                   input.data())
             : limit;
}

// Arguments shared by the scan helpers below.  The helpers intern nodes in
// pool, track generational flushes, optionally consult/populate dfa_cache, and
// push frames on stack through these references.
struct MatchCtx {
  ExprPool &pool;
  cpp::string_view input;
  DerivStack &stack;
  DerivMemo &memo;
  DFACache *dfa_cache = nullptr;
  int cflags;
  int eflags;
  uint8_t flushes = 0;
  bool has_prefix_byte = false;
  uint8_t prefix_byte = 0;
};

// Handles a REG_ESPACE error from derivative_impl() or make_alt().  On an
// unfrozen pool or a true heap allocation failure, resets Gen-1 if frozen and
// reports OutOfMemory.  On a node-limit or ByteSet-limit hit on a frozen pool,
// compacts Gen-1 in place up to MAX_GENERATION_FLUSHES times (when Gen-0 has
// headroom) and otherwise resets Gen-1 and returns FallbackNFA.
LIBC_NOINLINE FastMatchStatus handle_pool_error(MatchCtx &mc,
                                                ExprId &live_root) {
  if (!mc.pool.is_frozen())
    return FastMatchStatus::OutOfMemory;
  const bool hit_node_limit = mc.pool.size() >= mc.pool.max_nodes();
  const bool hit_bs_limit = mc.pool.num_byte_sets() >= ExprPool::MAX_BYTE_SETS;
  if (!hit_node_limit && !hit_bs_limit) {
    mc.pool.reset_to_base_generation();
    if (mc.dfa_cache)
      mc.dfa_cache->flush();
    return FastMatchStatus::OutOfMemory;
  }
  if (mc.flushes >= MAX_GENERATION_FLUSHES ||
      (hit_node_limit && mc.pool.base_size() >= mc.pool.max_nodes()) ||
      (hit_bs_limit &&
       mc.pool.base_byte_set_size() >= ExprPool::MAX_BYTE_SETS)) {
    mc.pool.reset_to_base_generation();
    if (mc.dfa_cache)
      mc.dfa_cache->flush();
    return FastMatchStatus::FallbackNFA;
  }
  const size_t before_nodes = mc.pool.size();
  const size_t before_bs = mc.pool.num_byte_sets();
  ExprId roots[1] = {live_root};
  mc.pool.flush_runtime_generation(roots);
  if (mc.dfa_cache)
    mc.dfa_cache->flush();
  live_root = roots[0];
  ++mc.flushes;
  const bool freed_needed =
      (!hit_node_limit || mc.pool.size() < before_nodes) &&
      (!hit_bs_limit || mc.pool.num_byte_sets() < before_bs);
  if (!freed_needed) {
    mc.pool.reset_to_base_generation();
    if (mc.dfa_cache)
      mc.dfa_cache->flush();
    return FastMatchStatus::FallbackNFA;
  }
  return FastMatchStatus::Match;
}

// Proactively compacts Gen-1 when runtime nodes reach RUNTIME_FLUSH_THRESHOLD.
// Returns FallbackNFA (after resetting Gen-1) once MAX_GENERATION_FLUSHES is
// exceeded or compaction cannot keep the pool below max_nodes().
FastMatchStatus maybe_flush_after_step(MatchCtx &mc, ExprId &live_root) {
  if (!mc.pool.should_flush())
    return FastMatchStatus::Match;
  if (mc.flushes >= MAX_GENERATION_FLUSHES) {
    mc.pool.reset_to_base_generation();
    if (mc.dfa_cache)
      mc.dfa_cache->flush();
    return FastMatchStatus::FallbackNFA;
  }
  ExprId roots[1] = {live_root};
  mc.pool.flush_runtime_generation(roots);
  if (mc.dfa_cache)
    mc.dfa_cache->flush();
  live_root = roots[0];
  ++mc.flushes;
  if (mc.pool.size() >= mc.pool.max_nodes()) {
    mc.pool.reset_to_base_generation();
    if (mc.dfa_cache)
      mc.dfa_cache->flush();
    return FastMatchStatus::FallbackNFA;
  }
  return FastMatchStatus::Match;
}

// Detects anchored self-loop states of the form Concat(Star(bs), tail) where
// tail requires a single leading literal byte X and bs matches all 255 bytes
// != X (e.g. ".*c", "[^:]*:bar", "[^\n]*\n").  Such states self-loop on all
// 255 bytes != X and can immediately use SIMD find_first_character(X).
bool detect_single_byte_self_loop(const ExprPool &pool, ExprId expr,
                                  uint8_t &exit_byte) {
  const Expr e = pool.get(expr);
  if (e.kind != ExprKind::Concat)
    return false;
  const Expr le = pool.get(e.bin.left);
  if (le.kind != ExprKind::Star)
    return false;
  const Expr be = pool.get(le.body);
  if (be.kind != ExprKind::ByteSet)
    return false;
  // Extract required leading literal byte from e.bin.right.
  ExprId cur = e.bin.right;
  while (true) {
    const Expr re = pool.get(cur);
    if (re.kind == ExprKind::Concat) {
      cur = re.bin.left;
      continue;
    }
    if (re.kind != ExprKind::Literal || re.lit.lo != re.lit.hi)
      return false;
    const uint8_t target = re.lit.lo;
    // Verify bs matches every byte != target (all 256 bytes, or all 255 bytes
    // except target).
    ByteSet expected = ALL_BYTES_SET;
    const ByteSet &bs = pool.get_byte_set(be.byte_set_id);
    if (bs == expected) {
      exit_byte = target;
      return true;
    }
    expected.reset(target);
    if (bs == expected) {
      exit_byte = target;
      return true;
    }
    return false;
  }
}

// Detects unanchored forward self-loop states of the form Alt(pattern, R) (in
// either branch order) where R satisfies detect_single_byte_self_loop(..., X)
// and D_y(pattern, ANCHOR_NONE) is guaranteed to be EMPTY_SET or R for every
// byte y != X:
//   - pattern = Concat(char_matcher, R) (e.g. "a.*c", "[a-z][^:]*:bar"), or
//   - pattern = Concat(Anchor(m), _) with m != 0 (e.g. "^foo:[^:]*:bar").
bool detect_unanchored_single_byte_self_loop(const ExprPool &pool, ExprId expr,
                                             ExprId pattern,
                                             uint8_t &exit_byte) {
  if (pattern == INVALID_EXPR_ID)
    return false;
  const Expr e = pool.get(expr);
  if (e.kind != ExprKind::Alt)
    return false;
  ExprId other = INVALID_EXPR_ID;
  if (e.bin.left == pattern)
    other = e.bin.right;
  else if (e.bin.right == pattern)
    other = e.bin.left;
  else
    return false;
  if (!detect_single_byte_self_loop(pool, other, exit_byte))
    return false;
  const Expr pe = pool.get(pattern);
  if (pe.kind != ExprKind::Concat)
    return false;
  const Expr ple = pool.get(pe.bin.left);
  if (pe.bin.right == other && is_char_matcher(ple.kind))
    return true;
  if (ple.kind == ExprKind::Anchor && ple.anchor_mask != ANCHOR_NONE)
    return true;
  return false;
}

// Inserts (expr, mode) into cache, flushing the cache once if full so callers
// always receive a valid tagged offset unless table growth hits heap OOM.
uint16_t cache_insert_state(DFACache &cache, const ExprPool &pool, ExprId expr,
                            DFACache::Mode mode,
                            ExprId unanchored_pattern = INVALID_EXPR_ID) {
  ErrorOr<bool> match_or = pool.is_nullable(expr, ANCHOR_NONE);
  if (!match_or.has_value())
    return DFACache::UNCOMPUTED;
  const bool is_match = *match_or;
  const bool is_dead = (mode == DFACache::Mode::Anchored) &&
                       (expr == EMPTY_SET_ID || expr == EMPTY_STR_ID);
  const bool is_univ =
      (mode == DFACache::Mode::Anchored) && is_universal_star(expr, pool);
  uint8_t accel_byte = 0;
  bool is_accel = false;
  if (!is_match && !is_dead) {
    if (mode == DFACache::Mode::Anchored)
      is_accel = detect_single_byte_self_loop(pool, expr, accel_byte);
    else if (mode == DFACache::Mode::UnanchoredFwd)
      is_accel = detect_unanchored_single_byte_self_loop(
          pool, expr, unanchored_pattern, accel_byte);
  }
  const bool is_eol_null =
      ((cache.anchor_mask() & ~BASIC_ANCHORS_MASK) == 0) &&
      ((pool.get(expr).nullable_mask & (1u << ANCHOR_EOL)) != 0);
  uint16_t tagged = cache.insert(expr, mode, is_match, is_dead, is_univ,
                                 is_accel, accel_byte, is_eol_null);
  if (tagged == DFACache::UNCOMPUTED && cache.is_full()) {
    cache.flush();
    tagged = cache.insert(expr, mode, is_match, is_dead, is_univ, is_accel,
                          accel_byte, is_eol_null);
  }
  return tagged;
}

// Interior byte slice [start, end) where all pattern anchors evaluate
// identically to ANCHOR_NONE on both sides of every byte step.
struct DfaSlice {
  size_t start = 0;
  size_t end = 0;
};

DfaSlice compute_fwd_dfa_slice(const MatchCtx &mc, size_t scan_start) {
  if (!mc.dfa_cache || !mc.dfa_cache->is_initialized() ||
      scan_start >= mc.input.size())
    return {0, 0};
  const uint8_t ua = mc.dfa_cache->anchor_mask();
  if (ua == 0)
    return {scan_start, mc.input.size()};
  if ((ua & ~BASIC_ANCHORS_MASK) != 0 || (mc.cflags & REG_NEWLINE) != 0)
    return {0, 0};
  size_t lo = scan_start;
  if ((ua & ANCHOR_BOL) != 0 && (mc.eflags & REG_NOTBOL) == 0 && lo == 0)
    lo = 1;
  size_t hi = mc.input.size();
  if ((ua & ANCHOR_EOL) != 0 && (mc.eflags & REG_NOTEOL) == 0 && hi > 0)
    --hi;
  if (lo >= hi)
    return {0, 0};
  return {lo, hi};
}

DfaSlice compute_rev_dfa_slice(const MatchCtx &mc, size_t horizon) {
  if (!mc.dfa_cache || !mc.dfa_cache->is_initialized() || horizon == 0)
    return {0, 0};
  const uint8_t ua = mc.dfa_cache->anchor_mask();
  if (ua == 0)
    return {0, horizon};
  if ((ua & ~BASIC_ANCHORS_MASK) != 0 || (mc.cflags & REG_NEWLINE) != 0)
    return {0, 0};
  size_t lo = 0;
  if ((ua & ANCHOR_BOL) != 0 && (mc.eflags & REG_NOTBOL) == 0)
    lo = 1;
  size_t hi = horizon;
  if ((ua & ANCHOR_EOL) != 0 && (mc.eflags & REG_NOTEOL) == 0 &&
      hi == mc.input.size() && hi > 0)
    --hi;
  if (lo >= hi)
    return {0, 0};
  return {lo, hi};
}

// Lazily allocates and initializes RegexInternal::dfa_cache on frozen pools
// that have runtime headroom.
DFACache *ensure_dfa_cache(RegexInternal &internal) {
  if (!internal.pool.is_frozen() ||
      internal.pool.base_size() >= internal.pool.max_nodes())
    return nullptr;
  if (!internal.dfa_cache) {
    auto c = make_unique<DFACache>();
    if (!c || !c->init(internal.pool, internal.cflags))
      return nullptr;
    internal.dfa_cache = c.take_unique();
  }
  return internal.dfa_cache.get();
}

// Evaluates derivative_impl(state, c, ...) with bounded generational flush and
// retry on node-limit hits.
FastMatchStatus derivative_with_flush(MatchCtx &mc, ExprId &state, uint8_t c,
                                      uint8_t ctx, ExprId &out) {
  while (true) {
    ErrorOr<ExprId> d =
        derivative_impl(state, c, mc.pool, ctx, mc.stack, mc.memo);
    if (d.has_value()) {
      out = *d;
      return FastMatchStatus::Match;
    }
    LIBC_ASSERT(d.error() == REG_ESPACE);
    FastMatchStatus st = handle_pool_error(mc, state);
    if (st != FastMatchStatus::Match)
      return st;
  }
}

// Evaluates pool.make_alt(gen0_base, rhs) with bounded generational flush and
// retry on node-limit hits.  gen0_base must remain valid across flushes.
FastMatchStatus make_alt_with_flush(MatchCtx &mc, ExprId gen0_base, ExprId &rhs,
                                    ExprId &out) {
  while (true) {
    ErrorOr<ExprId> next = mc.pool.make_alt(gen0_base, rhs);
    if (next.has_value()) {
      out = *next;
      return FastMatchStatus::Match;
    }
    LIBC_ASSERT(next.error() == REG_ESPACE);
    FastMatchStatus st = handle_pool_error(mc, rhs);
    if (st != FastMatchStatus::Match)
      return st;
  }
}

// Records a boundary transition (pos == 0 under ANCHOR_BOL or final byte under
// ANCHOR_NONE) into DFACache so basic ^/$ anchored patterns hit try_match_warm.
void record_basic_anchor_transition(MatchCtx &mc, ExprId pattern,
                                    ExprId prev_state, ExprId next_state,
                                    uint8_t c, uint8_t step_ctx,
                                    uint32_t gen_before) {
  if (!mc.dfa_cache || !mc.dfa_cache->is_initialized() ||
      mc.dfa_cache->generation() != gen_before)
    return;
  const uint8_t basic_ctx =
      step_ctx & mc.dfa_cache->anchor_mask() & BASIC_ANCHORS_MASK;
  DFACache::Mode from_mode;
  if (basic_ctx == ANCHOR_BOL)
    from_mode = DFACache::Mode::UnanchoredFwdBol;
  else if (basic_ctx == ANCHOR_NONE)
    from_mode = DFACache::Mode::UnanchoredFwd;
  else
    return;
  const uint16_t from_tagged =
      cache_insert_state(*mc.dfa_cache, mc.pool, prev_state, from_mode,
                         pattern);
  const uint16_t next_tagged =
      cache_insert_state(*mc.dfa_cache, mc.pool, next_state,
                         DFACache::Mode::UnanchoredFwd, pattern);
  if (from_tagged != DFACache::UNCOMPUTED &&
      next_tagged != DFACache::UNCOMPUTED &&
      mc.dfa_cache->generation() == gen_before)
    mc.dfa_cache->set_transition(from_tagged & DFACache::OFFSET_MASK, c,
                                 next_tagged);
}

// Result of find_first_match_end().
struct FirstMatchEnd {
  FastMatchStatus status = FastMatchStatus::NoMatch;
  size_t end_pos = 0;
  ExprId active_state = EMPTY_SET_ID;
  uint8_t end_ctx = 0;
};

// Unanchored forward scan that stops at the first offset where any match ends.
// On Match, end_pos is that offset, end_ctx is the anchor context there, and
// when need_active_state is true, active_state holds the partial matches that
// started before end_pos (a match starting at end_pos itself is not included).
LIBC_NOINLINE FirstMatchEnd find_first_match_end(MatchCtx &mc, ExprId pattern,
                                                 bool need_active_state) {
  FirstMatchEnd out;
  if (!mc.pool.is_valid_input(pattern) || pattern == EMPTY_SET_ID)
    return out;
  uint8_t ctx = ctx_at(mc.input, 0, mc.cflags, mc.eflags);
  ErrorOr<bool> init_null = mc.pool.is_nullable(pattern, ctx);
  if (!init_null.has_value()) {
    out.status = FastMatchStatus::OutOfMemory;
    return out;
  }
  if (*init_null) {
    out.status = FastMatchStatus::Match;
    out.end_ctx = ctx;
    return out;
  }

  ErrorOr<bool> bare_null = mc.pool.is_nullable(pattern, ANCHOR_NONE);
  if (!bare_null.has_value()) {
    out.status = FastMatchStatus::OutOfMemory;
    return out;
  }
  DfaSlice dfa_slice =
      *bare_null ? DfaSlice{0, 0} : compute_fwd_dfa_slice(mc, 0);

  // Unanchored substring search: at each byte, step active partial matches via
  // DFACache (on anchor-free interior slices) or derivative_with_flush() and
  // union with pattern so a new match can begin at the next boundary position.
  ExprId state = pattern;
  for (size_t pos = 0; pos < mc.input.size();) {
    if (state == pattern && mc.has_prefix_byte) {
      pos = skip_to_byte(mc.input, pos, mc.input.size(), mc.prefix_byte);
      if (pos >= mc.input.size())
        break;
      ctx = ctx_at(mc.input, pos, mc.cflags, mc.eflags);
    }
    if (pos >= dfa_slice.start && pos < dfa_slice.end) {
      uint16_t cur_tagged =
          cache_insert_state(*mc.dfa_cache, mc.pool, state,
                             DFACache::Mode::UnanchoredFwd, pattern);
      if (cur_tagged != DFACache::UNCOMPUTED) {
        uint16_t cur_off = cur_tagged & DFACache::OFFSET_MASK;
        uint32_t start_gen = mc.dfa_cache->generation();
        uint16_t start_off =
            (state == pattern) ? cur_off
                               : (mc.dfa_cache->lookup(
                                      pattern, DFACache::Mode::UnanchoredFwd) &
                                  DFACache::OFFSET_MASK);
        if ((cur_tagged & DFACache::SELF_LOOP_ACCEL_BIT) != 0)
          pos = skip_to_byte(mc.input, pos, dfa_slice.end,
                             mc.dfa_cache->accel_exit_byte_at(cur_off));
        bool state_in_cache = true;
        while (pos < dfa_slice.end) {
          if (mc.has_prefix_byte && start_off != DFACache::UNCOMPUTED &&
              cur_off == start_off && mc.dfa_cache->generation() == start_gen) {
            pos = skip_to_byte(mc.input, pos, dfa_slice.end, mc.prefix_byte);
            if (pos >= dfa_slice.end)
              break;
          }
          const uint8_t c = static_cast<uint8_t>(mc.input[pos]);
          const uint16_t cell = mc.dfa_cache->step(cur_off, c);
          if (LIBC_LIKELY(cell != DFACache::UNCOMPUTED &&
                          (cell & ~DFACache::OFFSET_MASK) == 0)) {
            cur_off = cell;
            ++pos;
            continue;
          }
          if ((cell & DFACache::SELF_LOOP_ACCEL_BIT) != 0) {
            cur_off = cell & DFACache::OFFSET_MASK;
            ++pos;
            pos = skip_to_byte(mc.input, pos, dfa_slice.end,
                               mc.dfa_cache->accel_exit_byte_at(cur_off));
            continue;
          }
          if ((cell & DFACache::MATCH_BIT) != 0) {
            out.status = FastMatchStatus::Match;
            out.end_pos = pos + 1;
            out.end_ctx = ctx_at(mc.input, pos + 1, mc.cflags, mc.eflags);
            if (need_active_state) {
              state = mc.dfa_cache->expr_at(cur_off);
              const uint32_t gen_before = mc.dfa_cache->generation();
              FastMatchStatus st = derivative_with_flush(
                  mc, state, c, ANCHOR_NONE, out.active_state);
              if (st != FastMatchStatus::Match) {
                out.status = st;
                return out;
              }
              if (mc.dfa_cache->generation() == gen_before) {
                const uint16_t anch_from = cache_insert_state(
                    *mc.dfa_cache, mc.pool, state, DFACache::Mode::Anchored);
                const uint16_t anch_to =
                    cache_insert_state(*mc.dfa_cache, mc.pool, out.active_state,
                                       DFACache::Mode::Anchored);
                if (anch_from != DFACache::UNCOMPUTED &&
                    anch_to != DFACache::UNCOMPUTED &&
                    mc.dfa_cache->generation() == gen_before)
                  mc.dfa_cache->set_transition(
                      anch_from & DFACache::OFFSET_MASK, c, anch_to);
              }
            }
            return out;
          }
          state = mc.dfa_cache->expr_at(cur_off);
          const uint32_t gen_before = mc.dfa_cache->generation();
          ExprId d = EMPTY_SET_ID;
          FastMatchStatus st =
              derivative_with_flush(mc, state, c, ANCHOR_NONE, d);
          if (st != FastMatchStatus::Match) {
            out.status = st;
            return out;
          }
          ErrorOr<bool> matched_or = mc.pool.is_nullable(d, ANCHOR_NONE);
          if (!matched_or.has_value()) {
            out.status = FastMatchStatus::OutOfMemory;
            return out;
          }
          const bool matched = *matched_or;
          ExprId next = EMPTY_SET_ID;
          st = make_alt_with_flush(mc, pattern, d, next);
          if (st != FastMatchStatus::Match) {
            out.status = st;
            return out;
          }
          if (mc.dfa_cache->generation() == gen_before) {
            const uint16_t next_tagged =
                cache_insert_state(*mc.dfa_cache, mc.pool, next,
                                   DFACache::Mode::UnanchoredFwd, pattern);
            if (next_tagged != DFACache::UNCOMPUTED &&
                mc.dfa_cache->generation() == gen_before)
              mc.dfa_cache->set_transition(cur_off, c, next_tagged);
            if (matched && need_active_state &&
                mc.dfa_cache->generation() == gen_before) {
              const uint16_t anch_from = cache_insert_state(
                  *mc.dfa_cache, mc.pool, state, DFACache::Mode::Anchored);
              const uint16_t anch_to = cache_insert_state(
                  *mc.dfa_cache, mc.pool, d, DFACache::Mode::Anchored);
              if (anch_from != DFACache::UNCOMPUTED &&
                  anch_to != DFACache::UNCOMPUTED &&
                  mc.dfa_cache->generation() == gen_before)
                mc.dfa_cache->set_transition(anch_from & DFACache::OFFSET_MASK,
                                             c, anch_to);
            }
          }
          if (matched) {
            out.status = FastMatchStatus::Match;
            out.end_pos = pos + 1;
            out.active_state = d;
            out.end_ctx = ctx_at(mc.input, pos + 1, mc.cflags, mc.eflags);
            return out;
          }
          state = next;
          st = maybe_flush_after_step(mc, state);
          if (st != FastMatchStatus::Match) {
            out.status = st;
            return out;
          }
          ++pos;
          cur_tagged =
              cache_insert_state(*mc.dfa_cache, mc.pool, state,
                                 DFACache::Mode::UnanchoredFwd, pattern);
          if (cur_tagged == DFACache::UNCOMPUTED) {
            state_in_cache = false;
            break;
          }
          cur_off = cur_tagged & DFACache::OFFSET_MASK;
          if (mc.has_prefix_byte && mc.dfa_cache->generation() != start_gen) {
            start_gen = mc.dfa_cache->generation();
            start_off = (state == pattern)
                            ? cur_off
                            : (mc.dfa_cache->lookup(
                                   pattern, DFACache::Mode::UnanchoredFwd) &
                               DFACache::OFFSET_MASK);
          }
          if ((cur_tagged & DFACache::SELF_LOOP_ACCEL_BIT) != 0)
            pos = skip_to_byte(mc.input, pos, dfa_slice.end,
                               mc.dfa_cache->accel_exit_byte_at(cur_off));
        }
        if (state_in_cache)
          state = mc.dfa_cache->expr_at(cur_off);
        ctx = ctx_at(mc.input, pos, mc.cflags, mc.eflags);
        if (pos >= mc.input.size())
          break;
        if (pos < dfa_slice.end)
          dfa_slice = {0, 0};
      } else {
        dfa_slice = {0, 0};
      }
    }

    const ExprId prev_state = state;
    const uint8_t step_ctx = ctx;
    const uint8_t step_c = static_cast<uint8_t>(mc.input[pos]);
    const uint32_t gen_before =
        mc.dfa_cache ? mc.dfa_cache->generation() : 0;
    const bool can_cache_boundary =
        mc.dfa_cache && mc.dfa_cache->is_initialized() && !*bare_null &&
        (mc.dfa_cache->anchor_mask() & ~BASIC_ANCHORS_MASK) == 0 &&
        (mc.cflags & REG_NEWLINE) == 0;

    ExprId d = EMPTY_SET_ID;
    FastMatchStatus st =
        derivative_with_flush(mc, state, step_c, step_ctx, d);
    if (st != FastMatchStatus::Match) {
      out.status = st;
      return out;
    }
    ctx = ctx_at(mc.input, pos + 1, mc.cflags, mc.eflags);
    ErrorOr<bool> d_null = mc.pool.is_nullable(d, ctx);
    if (!d_null.has_value()) {
      out.status = FastMatchStatus::OutOfMemory;
      return out;
    }
    bool hit = *d_null;
    if (!hit) {
      ErrorOr<bool> p_null = mc.pool.is_nullable(pattern, ctx);
      if (!p_null.has_value()) {
        out.status = FastMatchStatus::OutOfMemory;
        return out;
      }
      hit = *p_null;
    }
    if (hit) {
      if (can_cache_boundary && mc.dfa_cache->generation() == gen_before) {
        // Use non-flushing make_alt() so a pool limit here never resets Gen-1
        // and invalidates out.active_state (d).
        ErrorOr<ExprId> next_cached = mc.pool.make_alt(pattern, d);
        if (next_cached.has_value())
          record_basic_anchor_transition(mc, pattern, prev_state, *next_cached,
                                         step_c, step_ctx, gen_before);
      }
      out.status = FastMatchStatus::Match;
      out.end_pos = pos + 1;
      out.active_state = d;
      out.end_ctx = ctx;
      return out;
    }
    ExprId next = EMPTY_SET_ID;
    st = make_alt_with_flush(mc, pattern, d, next);
    if (st != FastMatchStatus::Match) {
      out.status = st;
      return out;
    }
    if (can_cache_boundary)
      record_basic_anchor_transition(mc, pattern, prev_state, next, step_c,
                                     step_ctx, gen_before);
    state = next;
    st = maybe_flush_after_step(mc, state);
    if (st != FastMatchStatus::Match) {
      out.status = st;
      return out;
    }
    ++pos;
  }
  return out;
}

// Steps the partial matches in state, which all started before first_end,
// without starting new ones, until none is left.  Writes the last offset at
// which one of them matched (the horizon) to out_horizon.
LIBC_NOINLINE FastMatchStatus find_match_horizon(MatchCtx &mc, ExprId state,
                                                 size_t first_end, uint8_t ctx,
                                                 size_t &out_horizon) {
  size_t horizon = first_end;
  DfaSlice dfa_slice = compute_fwd_dfa_slice(mc, first_end);
  for (size_t pos = first_end; pos < mc.input.size();) {
    if (state == EMPTY_SET_ID || state == EMPTY_STR_ID)
      break;
    if (pos >= dfa_slice.start && pos < dfa_slice.end) {
      uint16_t cur_tagged = cache_insert_state(*mc.dfa_cache, mc.pool, state,
                                               DFACache::Mode::Anchored);
      if (cur_tagged != DFACache::UNCOMPUTED) {
        uint16_t cur_off = cur_tagged & DFACache::OFFSET_MASK;
        if ((cur_tagged & DFACache::SELF_LOOP_ACCEL_BIT) != 0)
          pos = skip_to_byte(mc.input, pos, dfa_slice.end,
                             mc.dfa_cache->accel_exit_byte_at(cur_off));
        bool state_in_cache = true;
        bool terminated = false;
        while (pos < dfa_slice.end) {
          const uint8_t c = static_cast<uint8_t>(mc.input[pos]);
          const uint16_t cell = mc.dfa_cache->step(cur_off, c);
          if (LIBC_LIKELY(cell != DFACache::UNCOMPUTED &&
                          (cell & ~DFACache::OFFSET_MASK) == 0)) {
            cur_off = cell;
            ++pos;
            continue;
          }
          if (cell != DFACache::UNCOMPUTED) {
            if ((cell & DFACache::SELF_LOOP_ACCEL_BIT) != 0) {
              cur_off = cell & DFACache::OFFSET_MASK;
              ++pos;
              pos = skip_to_byte(mc.input, pos, dfa_slice.end,
                                 mc.dfa_cache->accel_exit_byte_at(cur_off));
              continue;
            }
            if ((cell & DFACache::MATCH_BIT) != 0)
              horizon = pos + 1;
            if ((cell & DFACache::DEAD_BIT) != 0) {
              terminated = true;
              break;
            }
            cur_off = cell & DFACache::OFFSET_MASK;
            ++pos;
            continue;
          }
          state = mc.dfa_cache->expr_at(cur_off);
          const uint32_t gen_before = mc.dfa_cache->generation();
          ExprId d = EMPTY_SET_ID;
          FastMatchStatus st =
              derivative_with_flush(mc, state, c, ANCHOR_NONE, d);
          if (st != FastMatchStatus::Match)
            return st;
          if (mc.dfa_cache->generation() == gen_before) {
            const uint16_t next_tagged = cache_insert_state(
                *mc.dfa_cache, mc.pool, d, DFACache::Mode::Anchored);
            if (next_tagged != DFACache::UNCOMPUTED &&
                mc.dfa_cache->generation() == gen_before)
              mc.dfa_cache->set_transition(cur_off, c, next_tagged);
          }
          state = d;
          ErrorOr<bool> st_null = mc.pool.is_nullable(state, ANCHOR_NONE);
          if (!st_null.has_value())
            return FastMatchStatus::OutOfMemory;
          if (*st_null)
            horizon = pos + 1;
          st = maybe_flush_after_step(mc, state);
          if (st != FastMatchStatus::Match)
            return st;
          ++pos;
          if (state == EMPTY_SET_ID || state == EMPTY_STR_ID) {
            terminated = true;
            break;
          }
          cur_tagged = cache_insert_state(*mc.dfa_cache, mc.pool, state,
                                          DFACache::Mode::Anchored);
          if (cur_tagged == DFACache::UNCOMPUTED) {
            state_in_cache = false;
            break;
          }
          cur_off = cur_tagged & DFACache::OFFSET_MASK;
          if ((cur_tagged & DFACache::SELF_LOOP_ACCEL_BIT) != 0)
            pos = skip_to_byte(mc.input, pos, dfa_slice.end,
                               mc.dfa_cache->accel_exit_byte_at(cur_off));
        }
        if (terminated)
          break;
        if (state_in_cache)
          state = mc.dfa_cache->expr_at(cur_off);
        ctx = ctx_at(mc.input, pos, mc.cflags, mc.eflags);
        if (pos >= mc.input.size())
          break;
        if (pos < dfa_slice.end)
          dfa_slice = {0, 0};
      } else {
        dfa_slice = {0, 0};
      }
    }

    ExprId d = EMPTY_SET_ID;
    FastMatchStatus st = derivative_with_flush(
        mc, state, static_cast<uint8_t>(mc.input[pos]), ctx, d);
    if (st != FastMatchStatus::Match)
      return st;
    state = d;
    ctx = ctx_at(mc.input, pos + 1, mc.cflags, mc.eflags);
    ErrorOr<bool> st_null = mc.pool.is_nullable(state, ctx);
    if (!st_null.has_value())
      return FastMatchStatus::OutOfMemory;
    if (*st_null)
      horizon = pos + 1;
    st = maybe_flush_after_step(mc, state);
    if (st != FastMatchStatus::Match)
      return st;
    ++pos;
  }
  out_horizon = horizon;
  return FastMatchStatus::Match;
}

// Scans backward from horizon with the reversed pattern and writes the lowest
// offset at which a match ending in [first_end, horizon] starts to out_start.
LIBC_NOINLINE FastMatchStatus find_leftmost_start(MatchCtx &mc,
                                                  ExprId reversed_pattern,
                                                  size_t first_end,
                                                  size_t horizon,
                                                  size_t &out_start) {
  LIBC_ASSERT(first_end >= 1 && first_end <= horizon &&
              horizon <= mc.input.size());
  size_t start = first_end;
  ExprId rev_state = reversed_pattern;
  uint8_t rctx = rev_ctx_at(mc.input, horizon, mc.cflags, mc.eflags);
  DfaSlice rev_slice = compute_rev_dfa_slice(mc, horizon);

  // TODO: Simplify with enumerate/reverse range adaptors once available in
  // src/__support/CPP/.
  for (size_t pos = horizon; pos > 0;) {
    const size_t prev = pos - 1;
    if (prev >= rev_slice.start && prev < rev_slice.end) {
      const bool unanchored = prev >= first_end;
      const size_t seg_lo =
          unanchored ? cpp::max(rev_slice.start, first_end) : rev_slice.start;
      const DFACache::Mode mode =
          unanchored ? DFACache::Mode::UnanchoredRev : DFACache::Mode::Anchored;
      uint16_t cur_tagged =
          cache_insert_state(*mc.dfa_cache, mc.pool, rev_state, mode);
      if (cur_tagged != DFACache::UNCOMPUTED) {
        uint16_t cur_off = cur_tagged & DFACache::OFFSET_MASK;
        bool state_in_cache = true;
        bool terminated = false;
        while (pos > seg_lo) {
          const size_t p = pos - 1;
          const uint8_t c = static_cast<uint8_t>(mc.input[p]);
          const uint16_t cell = mc.dfa_cache->step(cur_off, c);
          if (LIBC_LIKELY(cell != DFACache::UNCOMPUTED &&
                          (cell & ~DFACache::OFFSET_MASK) == 0)) {
            cur_off = cell;
            --pos;
            continue;
          }
          if (cell != DFACache::UNCOMPUTED) {
            if (!unanchored) {
              if ((cell & DFACache::MATCH_BIT) != 0)
                start = p;
              if ((cell & DFACache::DEAD_BIT) != 0) {
                terminated = true;
                break;
              }
            }
            cur_off = cell & DFACache::OFFSET_MASK;
            --pos;
            continue;
          }
          rev_state = mc.dfa_cache->expr_at(cur_off);
          const uint32_t gen_before = mc.dfa_cache->generation();
          ExprId d = EMPTY_SET_ID;
          FastMatchStatus st =
              derivative_with_flush(mc, rev_state, c, ANCHOR_NONE, d);
          if (st != FastMatchStatus::Match)
            return st;
          ExprId next = d;
          if (unanchored) {
            st = make_alt_with_flush(mc, reversed_pattern, d, next);
            if (st != FastMatchStatus::Match)
              return st;
          } else {
            ErrorOr<bool> d_null = mc.pool.is_nullable(d, ANCHOR_NONE);
            if (!d_null.has_value())
              return FastMatchStatus::OutOfMemory;
            if (*d_null)
              start = p;
          }
          if (mc.dfa_cache->generation() == gen_before) {
            const uint16_t next_tagged =
                cache_insert_state(*mc.dfa_cache, mc.pool, next, mode);
            if (next_tagged != DFACache::UNCOMPUTED &&
                mc.dfa_cache->generation() == gen_before)
              mc.dfa_cache->set_transition(cur_off, c, next_tagged);
          }
          rev_state = next;
          st = maybe_flush_after_step(mc, rev_state);
          if (st != FastMatchStatus::Match)
            return st;
          --pos;
          if (!unanchored &&
              (rev_state == EMPTY_SET_ID || rev_state == EMPTY_STR_ID)) {
            terminated = true;
            break;
          }
          cur_tagged =
              cache_insert_state(*mc.dfa_cache, mc.pool, rev_state, mode);
          if (cur_tagged == DFACache::UNCOMPUTED) {
            state_in_cache = false;
            break;
          }
          cur_off = cur_tagged & DFACache::OFFSET_MASK;
        }
        if (terminated)
          break;
        if (state_in_cache)
          rev_state = mc.dfa_cache->expr_at(cur_off);
        rctx = rev_ctx_at(mc.input, pos, mc.cflags, mc.eflags);
        if (pos == 0)
          break;
        if (pos > seg_lo)
          rev_slice = {0, 0};
        continue;
      }
      rev_slice = {0, 0};
    }

    ExprId d = EMPTY_SET_ID;
    FastMatchStatus st = derivative_with_flush(
        mc, rev_state, static_cast<uint8_t>(mc.input[prev]), rctx, d);
    if (st != FastMatchStatus::Match)
      return st;
    rctx = rev_ctx_at(mc.input, prev, mc.cflags, mc.eflags);
    if (prev >= first_end) {
      ExprId next = EMPTY_SET_ID;
      st = make_alt_with_flush(mc, reversed_pattern, d, next);
      if (st != FastMatchStatus::Match)
        return st;
      rev_state = next;
    } else {
      ErrorOr<bool> d_null = mc.pool.is_nullable(d, rctx);
      if (!d_null.has_value())
        return FastMatchStatus::OutOfMemory;
      if (*d_null)
        start = prev;
      rev_state = d;
      if (rev_state == EMPTY_SET_ID || rev_state == EMPTY_STR_ID)
        break;
    }
    st = maybe_flush_after_step(mc, rev_state);
    if (st != FastMatchStatus::Match)
      return st;
    --pos;
  }
  if (start >= first_end) {
    ErrorOr<bool> rev_null =
        mc.pool.is_nullable(reversed_pattern, rev_ctx_at(mc.input, first_end,
                                                         mc.cflags, mc.eflags));
    LIBC_ASSERT(horizon == first_end && (!rev_null.has_value() || *rev_null));
    (void)rev_null;
  }
  out_start = start;
  return FastMatchStatus::Match;
}

// Anchored forward scan from start, where a match is known to start.  Writes
// the last offset at which pattern matches to out_end.
LIBC_NOINLINE FastMatchStatus find_longest_end(MatchCtx &mc, ExprId pattern,
                                               size_t start, size_t &out_end) {
  LIBC_ASSERT(start <= mc.input.size());
  ExprId fwd_state = pattern;
  uint8_t ctx = ctx_at(mc.input, start, mc.cflags, mc.eflags);
  size_t end = start;
  DfaSlice dfa_slice = compute_fwd_dfa_slice(mc, start);

  for (size_t pos = start; pos < mc.input.size();) {
    // Fast-forward leading literal chains directly against input without
    // interning intermediate derivative states.
    while (pos < mc.input.size()) {
      const Expr fe = mc.pool.get(fwd_state);
      if (fe.kind == ExprKind::Literal) {
        const uint8_t b = static_cast<uint8_t>(mc.input[pos]);
        if (b == fe.lit.lo || b == fe.lit.hi) {
          ++pos;
          end = pos;
        }
        fwd_state = EMPTY_SET_ID;
        break;
      }
      if (fe.kind == ExprKind::Concat) {
        const Expr le = mc.pool.get(fe.bin.left);
        if (le.kind == ExprKind::Literal) {
          const uint8_t b = static_cast<uint8_t>(mc.input[pos]);
          if (b != le.lit.lo && b != le.lit.hi) {
            fwd_state = EMPTY_SET_ID;
            break;
          }
          ++pos;
          fwd_state = fe.bin.right;
          ctx = ctx_at(mc.input, pos, mc.cflags, mc.eflags);
          ErrorOr<bool> fwd_null = mc.pool.is_nullable(fwd_state, ctx);
          if (!fwd_null.has_value())
            return FastMatchStatus::OutOfMemory;
          if (*fwd_null)
            end = pos;
          continue;
        }
      }
      break;
    }
    if (pos >= mc.input.size())
      break;
    if (is_universal_star(fwd_state, mc.pool)) {
      end = mc.input.size();
      break;
    }
    if (fwd_state == EMPTY_STR_ID || fwd_state == EMPTY_SET_ID)
      break;
    if (pos >= dfa_slice.start && pos < dfa_slice.end) {
      uint16_t cur_tagged = cache_insert_state(
          *mc.dfa_cache, mc.pool, fwd_state, DFACache::Mode::Anchored);
      if (cur_tagged != DFACache::UNCOMPUTED) {
        uint16_t cur_off = cur_tagged & DFACache::OFFSET_MASK;
        if ((cur_tagged & DFACache::SELF_LOOP_ACCEL_BIT) != 0)
          pos = skip_to_byte(mc.input, pos, dfa_slice.end,
                             mc.dfa_cache->accel_exit_byte_at(cur_off));
        bool state_in_cache = true;
        bool terminated = false;
        while (pos < dfa_slice.end) {
          const uint8_t c = static_cast<uint8_t>(mc.input[pos]);
          const uint16_t cell = mc.dfa_cache->step(cur_off, c);
          if (LIBC_LIKELY(cell != DFACache::UNCOMPUTED &&
                          (cell & ~DFACache::OFFSET_MASK) == 0)) {
            cur_off = cell;
            ++pos;
            continue;
          }
          if (cell != DFACache::UNCOMPUTED) {
            if ((cell & DFACache::SELF_LOOP_ACCEL_BIT) != 0) {
              cur_off = cell & DFACache::OFFSET_MASK;
              ++pos;
              pos = skip_to_byte(mc.input, pos, dfa_slice.end,
                                 mc.dfa_cache->accel_exit_byte_at(cur_off));
              continue;
            }
            const uint16_t next_off = cell & DFACache::OFFSET_MASK;
            if ((cell & DFACache::MATCH_BIT) != 0) {
              end = pos + 1;
              if (LIBC_UNLIKELY(mc.dfa_cache->is_universal_star_at(next_off))) {
                end = mc.input.size();
                terminated = true;
                break;
              }
            }
            if ((cell & DFACache::DEAD_BIT) != 0) {
              terminated = true;
              break;
            }
            cur_off = next_off;
            ++pos;
            continue;
          }
          fwd_state = mc.dfa_cache->expr_at(cur_off);
          const uint32_t gen_before = mc.dfa_cache->generation();
          ExprId d = EMPTY_SET_ID;
          FastMatchStatus st =
              derivative_with_flush(mc, fwd_state, c, ANCHOR_NONE, d);
          if (st != FastMatchStatus::Match)
            return st;
          if (mc.dfa_cache->generation() == gen_before) {
            const uint16_t next_tagged = cache_insert_state(
                *mc.dfa_cache, mc.pool, d, DFACache::Mode::Anchored);
            if (next_tagged != DFACache::UNCOMPUTED &&
                mc.dfa_cache->generation() == gen_before)
              mc.dfa_cache->set_transition(cur_off, c, next_tagged);
          }
          fwd_state = d;
          if (fwd_state == EMPTY_SET_ID) {
            terminated = true;
            break;
          }
          ErrorOr<bool> fwd_null = mc.pool.is_nullable(fwd_state, ANCHOR_NONE);
          if (!fwd_null.has_value())
            return FastMatchStatus::OutOfMemory;
          if (*fwd_null)
            end = pos + 1;
          if (is_universal_star(fwd_state, mc.pool)) {
            end = mc.input.size();
            terminated = true;
            break;
          }
          if (fwd_state == EMPTY_STR_ID) {
            terminated = true;
            break;
          }
          st = maybe_flush_after_step(mc, fwd_state);
          if (st != FastMatchStatus::Match)
            return st;
          ++pos;
          cur_tagged = cache_insert_state(*mc.dfa_cache, mc.pool, fwd_state,
                                          DFACache::Mode::Anchored);
          if (cur_tagged == DFACache::UNCOMPUTED) {
            state_in_cache = false;
            break;
          }
          cur_off = cur_tagged & DFACache::OFFSET_MASK;
          if ((cur_tagged & DFACache::SELF_LOOP_ACCEL_BIT) != 0)
            pos = skip_to_byte(mc.input, pos, dfa_slice.end,
                               mc.dfa_cache->accel_exit_byte_at(cur_off));
        }
        if (terminated)
          break;
        if (state_in_cache)
          fwd_state = mc.dfa_cache->expr_at(cur_off);
        ctx = ctx_at(mc.input, pos, mc.cflags, mc.eflags);
        if (pos >= mc.input.size())
          break;
        if (pos < dfa_slice.end)
          dfa_slice = {0, 0};
      } else {
        dfa_slice = {0, 0};
      }
    }

    ExprId d = EMPTY_SET_ID;
    FastMatchStatus st = derivative_with_flush(
        mc, fwd_state, static_cast<uint8_t>(mc.input[pos]), ctx, d);
    if (st != FastMatchStatus::Match)
      return st;
    fwd_state = d;
    if (fwd_state == EMPTY_SET_ID)
      break;
    ctx = ctx_at(mc.input, pos + 1, mc.cflags, mc.eflags);
    ErrorOr<bool> fwd_null = mc.pool.is_nullable(fwd_state, ctx);
    if (!fwd_null.has_value())
      return FastMatchStatus::OutOfMemory;
    if (*fwd_null)
      end = pos + 1;
    st = maybe_flush_after_step(mc, fwd_state);
    if (st != FastMatchStatus::Match)
      return st;
    ++pos;
  }
  if (end <= start) {
    ErrorOr<bool> p_null = mc.pool.is_nullable(
        pattern, ctx_at(mc.input, start, mc.cflags, mc.eflags));
    LIBC_ASSERT(!p_null.has_value() || *p_null);
    (void)p_null;
  }
  out_end = end;
  return FastMatchStatus::Match;
}

// Hard cap on lock-free Antimirov / Bit-Vector fallback NFA states compiled
// from Gen-0.  Matched to MAX_REPEAT_EXPANSION (32,768) so single-level
// compound repetitions fit cleanly when fallback triggers, while keeping
// fallback memory strictly bounded (states are allocated lazily from
// base_size + 2, peaking at 512 KiB).  We intentionally do NOT reject patterns
// at regcomp time whose unrolled Thompson NFA would exceed this cap: large
// hash-consed DAG grammars (e.g., RFC-2822 email grammar, 31 KiB -> 133
// ExprPool nodes vs ~963k unrolled NFA states) run in microseconds in the
// primary Brzozowski derivative engine without ever invoking AntimirovNFA.
constexpr size_t MAX_ANTIMIROV_STATES = 32768;
constexpr size_t INITIAL_NFA_CAPACITY = 32;

// 256-bit shift-register counter for 1-byte bounded repetitions B{min, max}
// (0 <= min, max <= 255), implementing OOPSLA 2020/2023 Bit-Vector Automata.
struct CountVec256 {
  cpp::array<uint64_t, 4> w{};

  constexpr void clear() { w = {}; }

  constexpr bool empty() const { return (w[0] | w[1] | w[2] | w[3]) == 0; }

  constexpr void set(uint16_t bit) {
    LIBC_ASSERT(bit < 256);
    w[bit >> 6] |= uint64_t(1) << (bit & 63);
  }

  constexpr bool test(uint16_t bit) const {
    LIBC_ASSERT(bit < 256);
    return ((w[bit >> 6] >> (bit & 63)) & 1) != 0;
  }

  constexpr void operator|=(const CountVec256 &other) {
    for (size_t i = 0; i < 4; ++i)
      w[i] |= other.w[i];
  }

  static constexpr CountVec256 prefix_mask(uint16_t hi) {
    LIBC_ASSERT(hi < 256);
    CountVec256 m;
    const size_t top = hi >> 6;
    for (size_t i = 0; i < top; ++i)
      m.w[i] = ~uint64_t(0);
    m.w[top] = (~uint64_t(0)) >> (63 - (hi & 63));
    return m;
  }

  constexpr CountVec256 shift_left_1_clamped(uint16_t lim) const {
    LIBC_ASSERT(lim < 256);
    CountVec256 out;
    out.w[3] = (w[3] << 1) | (w[2] >> 63);
    out.w[2] = (w[2] << 1) | (w[1] >> 63);
    out.w[1] = (w[1] << 1) | (w[0] >> 63);
    out.w[0] = (w[0] << 1);
    const CountVec256 mask = prefix_mask(lim);
    for (size_t i = 0; i < 4; ++i)
      out.w[i] &= mask.w[i];
    return out;
  }

  constexpr bool any_in_range(uint16_t lo, uint16_t hi) const {
    LIBC_ASSERT(lo <= hi && hi < 256);
    const CountVec256 hi_mask = prefix_mask(hi);
    if (lo == 0) {
      return ((w[0] & hi_mask.w[0]) | (w[1] & hi_mask.w[1]) |
              (w[2] & hi_mask.w[2]) | (w[3] & hi_mask.w[3])) != 0;
    }
    const CountVec256 lo_mask = prefix_mask(static_cast<uint16_t>(lo - 1));
    return ((w[0] & (hi_mask.w[0] & ~lo_mask.w[0])) |
            (w[1] & (hi_mask.w[1] & ~lo_mask.w[1])) |
            (w[2] & (hi_mask.w[2] & ~lo_mask.w[2])) |
            (w[3] & (hi_mask.w[3] & ~lo_mask.w[3]))) != 0;
  }
};

struct CompileTask {
  ExprId id;
  uint32_t entry;
  uint32_t exit;

  CompileTask() = default;
  constexpr CompileTask(ExprId expr_id, uint32_t en, uint32_t ex)
      : id(expr_id), entry(en), exit(ex) {}
};
static_assert(cpp::is_trivially_constructible<CompileTask>::value);

// Lazily compiles and caches the immutable AntimirovNFA on RegexInternal so
// repeated fallback regexec calls skip recompilation while staying lock-free
// during NFA execution.  Caller must NOT hold internal.lock.
const AntimirovNFA *get_or_compile_antimirov(RegexInternal &internal,
                                             bool reversed) {
  auto &slot = reversed ? internal.antimirov_rev : internal.antimirov_fwd;
  {
    RegexReadGuard rguard(internal.lock);
    if (const AntimirovNFA *cached = slot.get())
      return cached;
  }
  RegexWriteGuard wguard(internal.lock);
  if (const AntimirovNFA *cached = slot.get())
    return cached;
  auto compiled = make_unique<AntimirovNFA>();
  if (!compiled)
    return nullptr;
  const ExprId root = reversed ? internal.reversed_root : internal.root;
  if (!compiled->compile(internal.pool, root))
    return nullptr;
  const AntimirovNFA *ptr = compiled.get();
  slot = compiled.take_unique();
  return ptr;
}

// Active NFA state set with O(1) generation-stamped clearing and per-state
// 256-bit counter storage for BitVecRepeat states.
class AntimirovStateSet {
  cpp::unique_ptr<uint32_t[]> list;
  cpp::unique_ptr<uint32_t[]> present_gen;
  cpp::unique_ptr<CountVec256[]> bvs;
  uint32_t num_states = 0;
  uint32_t len = 0;
  uint32_t gen = 1;
  bool accept = false;

public:
  AntimirovStateSet() = default;
  AntimirovStateSet(AntimirovStateSet &&) = delete;
  AntimirovStateSet &operator=(AntimirovStateSet &&) = delete;

  [[nodiscard]] bool init(uint32_t n_states, uint16_t n_bvs) {
    num_states = n_states;
    auto l = make_unique_for_overwrite<uint32_t[]>(n_states);
    if (!l)
      return false;
    auto p = make_unique<uint32_t[]>(n_states);
    if (!p)
      return false;
    if (n_bvs > 0) {
      auto b = make_unique<CountVec256[]>(n_bvs);
      if (!b)
        return false;
      bvs = b.take_unique();
    }
    list = l.take_unique();
    present_gen = p.take_unique();
    len = 0;
    gen = 1;
    accept = false;
    return true;
  }

  void clear() {
    len = 0;
    accept = false;
    ++gen;
    if (LIBC_UNLIKELY(gen == 0)) {
      for (uint32_t i = 0; i < num_states; ++i)
        present_gen[i] = 0;
      gen = 1;
    }
  }

  void add_state(uint32_t s) {
    LIBC_ASSERT(s < num_states);
    if (present_gen[s] != gen) {
      present_gen[s] = gen;
      list[len] = s;
      ++len;
    }
  }

  // Ensures BitVecRepeat state s is active in this generation, clearing stale
  // counter bits from previous generations on first insertion.
  CountVec256 &add_bv_state(uint32_t s, uint16_t bv_idx) {
    LIBC_ASSERT(s < num_states);
    if (present_gen[s] != gen) {
      present_gen[s] = gen;
      list[len] = s;
      ++len;
      bvs[bv_idx].clear();
    }
    return bvs[bv_idx];
  }

  const CountVec256 &bv_at(uint16_t bv_idx) const { return bvs[bv_idx]; }
  void mark_accept() { accept = true; }
  bool has_accept() const { return accept; }
  bool empty() const { return len == 0; }
  uint32_t size() const { return len; }
  uint32_t state_at(uint32_t idx) const { return list[idx]; }

  void swap(AntimirovStateSet &other) {
    cpp::swap(list, other.list);
    cpp::swap(present_gen, other.present_gen);
    cpp::swap(bvs, other.bvs);
    cpp::swap(num_states, other.num_states);
    cpp::swap(len, other.len);
    cpp::swap(gen, other.gen);
    cpp::swap(accept, other.accept);
  }
};

// Reusable caller-local simulation state for AntimirovNFA scans.
class AntimirovRunner {
  cpp::unique_ptr<uint32_t[]> enter_gen;
  cpp::unique_ptr<uint32_t[]> exit_gen;
  cpp::unique_ptr<uint32_t[]> worklist;
  uint32_t num_states = 0;
  uint16_t num_bvs = 0;
  uint32_t cur_gen = 1;
  uint32_t wl_len = 0;

  void begin_epsilon_gen() {
    ++cur_gen;
    if (LIBC_UNLIKELY(cur_gen == 0)) {
      for (uint32_t i = 0; i < num_states; ++i)
        enter_gen[i] = 0;
      for (uint16_t i = 0; i < num_bvs; ++i)
        exit_gen[i] = 0;
      cur_gen = 1;
    }
  }

  void push_work(uint32_t u) {
    LIBC_ASSERT(u < num_states);
    if (enter_gen[u] != cur_gen) {
      enter_gen[u] = cur_gen;
      LIBC_ASSERT(wl_len < num_states);
      worklist[wl_len] = u;
      ++wl_len;
    }
  }

  void drain_worklist(const AntimirovNFA &nfa, uint8_t ctx,
                      AntimirovStateSet &target) {
    while (wl_len > 0) {
      --wl_len;
      const uint32_t u = worklist[wl_len];
      const NfaState &st = nfa.states[u];
      switch (st.kind) {
      case NfaKind::Dead:
        break;
      case NfaKind::Accept:
        target.mark_accept();
        break;
      case NfaKind::Literal:
      case NfaKind::ByteSet:
        target.add_state(u);
        break;
      case NfaKind::Anchor:
        if ((ctx & st.data8_a) == st.data8_a)
          push_work(st.out1);
        break;
      case NfaKind::Split:
        push_work(st.out2);
        push_work(st.out1);
        break;
      case NfaKind::BitVecRepeat:
        target.add_bv_state(u, st.bv_idx).set(0);
        if (st.bv_min == 0 && exit_gen[st.bv_idx] != cur_gen) {
          exit_gen[st.bv_idx] = cur_gen;
          push_work(st.out1);
        }
        break;
      }
    }
  }

public:
  AntimirovStateSet cur;
  AntimirovStateSet next;

  AntimirovRunner() = default;
  AntimirovRunner(AntimirovRunner &&) = delete;
  AntimirovRunner &operator=(AntimirovRunner &&) = delete;

  [[nodiscard]] bool init(const AntimirovNFA &nfa) {
    num_states = nfa.num_states;
    num_bvs = nfa.num_bvs;
    if (!cur.init(num_states, num_bvs) || !next.init(num_states, num_bvs))
      return false;
    auto eg = make_unique<uint32_t[]>(num_states);
    if (!eg)
      return false;
    auto wl = make_unique_for_overwrite<uint32_t[]>(num_states);
    if (!wl)
      return false;
    if (num_bvs > 0) {
      auto xg = make_unique<uint32_t[]>(num_bvs);
      if (!xg)
        return false;
      exit_gen = xg.take_unique();
    }
    enter_gen = eg.take_unique();
    worklist = wl.take_unique();
    cur_gen = 1;
    wl_len = 0;
    return true;
  }

  void start_at(const AntimirovNFA &nfa, uint8_t ctx) {
    cur.clear();
    begin_epsilon_gen();
    wl_len = 0;
    push_work(nfa.start);
    drain_worklist(nfa, ctx, cur);
  }

  // Advances cur across byte c and closes epsilons at ctx_next into next.
  void step_and_close(const ExprPool &pool, const AntimirovNFA &nfa, uint8_t c,
                      uint8_t ctx_next) {
    next.clear();
    begin_epsilon_gen();
    wl_len = 0;
    const uint32_t cur_len = cur.size();
    for (uint32_t i = 0; i < cur_len; ++i) {
      const uint32_t s = cur.state_at(i);
      const NfaState &st = nfa.states[s];
      switch (st.kind) {
      case NfaKind::Literal:
        if (c == st.data8_a || c == st.data8_b)
          push_work(st.out1);
        break;
      case NfaKind::ByteSet:
        if (pool.get_base_byte_set(st.out2).test(c))
          push_work(st.out1);
        break;
      case NfaKind::BitVecRepeat: {
        const bool matched = (st.out2 == UINT32_MAX)
                                 ? (c == st.data8_a || c == st.data8_b)
                                 : pool.get_base_byte_set(st.out2).test(c);
        if (matched) {
          const uint16_t lim =
              (st.bv_max == REPEAT_INF) ? st.bv_min : st.bv_max;
          const CountVec256 &prev_bv = cur.bv_at(st.bv_idx);
          CountVec256 shifted = prev_bv.shift_left_1_clamped(lim);
          if (st.bv_max == REPEAT_INF && prev_bv.test(st.bv_min))
            shifted.set(st.bv_min);
          if (!shifted.empty())
            next.add_bv_state(s, st.bv_idx) |= shifted;
        }
        break;
      }
      case NfaKind::Dead:
      case NfaKind::Accept:
      case NfaKind::Anchor:
      case NfaKind::Split:
        LIBC_ASSERT(false);
        break;
      }
    }

    const uint32_t bv_len = next.size();
    for (uint32_t i = 0; i < bv_len; ++i) {
      const uint32_t s = next.state_at(i);
      const NfaState &st = nfa.states[s];
      LIBC_ASSERT(st.kind == NfaKind::BitVecRepeat);
      const uint16_t lim = (st.bv_max == REPEAT_INF) ? st.bv_min : st.bv_max;
      if (next.bv_at(st.bv_idx).any_in_range(st.bv_min, lim)) {
        exit_gen[st.bv_idx] = cur_gen;
        push_work(st.out1);
      }
    }
    drain_worklist(nfa, ctx_next, next);
  }

  // Unions a fresh start at ctx_next into next (reusing the active cur_gen if
  // fresh_gen is false, or starting a new generation if accepts_empty_at ran).
  void add_start_into_next(const AntimirovNFA &nfa, uint8_t ctx_next,
                           bool fresh_gen) {
    if (fresh_gen) {
      begin_epsilon_gen();
      wl_len = 0;
    }
    push_work(nfa.start);
    drain_worklist(nfa, ctx_next, next);
  }

  // Returns true iff nfa can reach Accept via epsilons alone at ctx without
  // mutating cur or next.
  bool accepts_empty_at(const AntimirovNFA &nfa, uint8_t ctx) {
    begin_epsilon_gen();
    wl_len = 0;
    push_work(nfa.start);
    while (wl_len > 0) {
      --wl_len;
      const uint32_t u = worklist[wl_len];
      const NfaState &st = nfa.states[u];
      switch (st.kind) {
      case NfaKind::Accept:
        return true;
      case NfaKind::Anchor:
        if ((ctx & st.data8_a) == st.data8_a)
          push_work(st.out1);
        break;
      case NfaKind::Split:
        push_work(st.out2);
        push_work(st.out1);
        break;
      case NfaKind::BitVecRepeat:
        if (st.bv_min == 0)
          push_work(st.out1);
        break;
      case NfaKind::Dead:
      case NfaKind::Literal:
      case NfaKind::ByteSet:
        break;
      }
    }
    return false;
  }
};

// Scan 1 (lock-free): finds the first match end; on Match leaves runner.cur
// holding partial matches that started strictly before out_end.
MatchResult antimirov_find_first_match_end(const ExprPool &pool,
                                           const AntimirovNFA &nfa,
                                           AntimirovRunner &runner,
                                           ExprId pattern,
                                           cpp::string_view input, int cflags,
                                           int eflags, size_t &out_end) {
  const Expr pat_expr = pool.get_base(pattern);
  uint8_t ctx = ctx_at(input, 0, cflags, eflags);
  runner.start_at(nfa, ctx);
  if (runner.cur.has_accept()) {
    out_end = 0;
    return MatchResult::Match;
  }
  for (size_t pos = 0; pos < input.size(); ++pos) {
    ctx = ctx_at(input, pos + 1, cflags, eflags);
    runner.step_and_close(pool, nfa, static_cast<uint8_t>(input[pos]), ctx);
    bool checked_empty = false;
    bool start_empty = false;
    if (!runner.next.has_accept()) {
      if (LIBC_UNLIKELY(pat_expr.has_extended_anchors)) {
        checked_empty = true;
        start_empty = runner.accepts_empty_at(nfa, ctx);
      } else {
        start_empty = ((pat_expr.nullable_mask >> (ctx & BASIC_ANCHORS_MASK)) &
                       NULLABLE_NO_ANCHORS) != 0;
      }
    }
    if (runner.next.has_accept() || start_empty) {
      out_end = pos + 1;
      runner.cur.swap(runner.next);
      return MatchResult::Match;
    }
    runner.add_start_into_next(nfa, ctx, checked_empty);
    runner.cur.swap(runner.next);
  }
  return MatchResult::NoMatch;
}

// Scan 2 (lock-free): extends partial matches in runner.cur from first_end to
// find the horizon.
size_t antimirov_find_match_horizon(const ExprPool &pool,
                                    const AntimirovNFA &nfa,
                                    AntimirovRunner &runner,
                                    cpp::string_view input, size_t first_end,
                                    int cflags, int eflags) {
  size_t horizon = first_end;
  for (size_t pos = first_end; pos < input.size(); ++pos) {
    if (runner.cur.empty())
      break;
    const uint8_t ctx = ctx_at(input, pos + 1, cflags, eflags);
    runner.step_and_close(pool, nfa, static_cast<uint8_t>(input[pos]), ctx);
    if (runner.next.has_accept())
      horizon = pos + 1;
    runner.cur.swap(runner.next);
  }
  return horizon;
}

// Scan 3 (lock-free): backward scan from horizon with reversed_pattern to find
// the leftmost match start.
MatchResult antimirov_find_leftmost_start(const ExprPool &pool,
                                          const AntimirovNFA &rev_nfa,
                                          cpp::string_view input,
                                          size_t first_end, size_t horizon,
                                          int cflags, int eflags,
                                          size_t &out_start) {
  auto rev_runner_alloc = make_unique<AntimirovRunner>();
  if (!rev_runner_alloc || !rev_runner_alloc->init(rev_nfa))
    return MatchResult::OutOfMemory;
  AntimirovRunner &rev_runner = *rev_runner_alloc;

  size_t start = first_end;
  uint8_t rctx = rev_ctx_at(input, horizon, cflags, eflags);
  rev_runner.start_at(rev_nfa, rctx);
  for (size_t pos = horizon; pos > 0; --pos) {
    const size_t prev = pos - 1;
    rctx = rev_ctx_at(input, prev, cflags, eflags);
    rev_runner.step_and_close(pool, rev_nfa, static_cast<uint8_t>(input[prev]),
                              rctx);
    if (prev >= first_end) {
      rev_runner.add_start_into_next(rev_nfa, rctx, /*fresh_gen=*/false);
      rev_runner.cur.swap(rev_runner.next);
    } else {
      if (rev_runner.next.has_accept())
        start = prev;
      rev_runner.cur.swap(rev_runner.next);
      if (rev_runner.cur.empty())
        break;
    }
  }
  out_start = start;
  return MatchResult::Match;
}

// Scan 4 (lock-free): anchored forward scan from start to find the longest end.
size_t antimirov_find_longest_end(const ExprPool &pool, const AntimirovNFA &nfa,
                                  AntimirovRunner &runner,
                                  cpp::string_view input, size_t start,
                                  int cflags, int eflags) {
  size_t end = start;
  runner.start_at(nfa, ctx_at(input, start, cflags, eflags));
  for (size_t pos = start; pos < input.size(); ++pos) {
    if (runner.cur.empty())
      break;
    const uint8_t ctx = ctx_at(input, pos + 1, cflags, eflags);
    runner.step_and_close(pool, nfa, static_cast<uint8_t>(input[pos]), ctx);
    if (runner.next.has_accept())
      end = pos + 1;
    runner.cur.swap(runner.next);
  }
  return end;
}

MatchResult fast_status_to_result(FastMatchStatus st) {
  switch (st) {
  case FastMatchStatus::Match:
    return MatchResult::Match;
  case FastMatchStatus::NoMatch:
    return MatchResult::NoMatch;
  case FastMatchStatus::OutOfMemory:
    return MatchResult::OutOfMemory;
  case FastMatchStatus::FallbackNFA:
    LIBC_ASSERT(false);
    __builtin_unreachable();
  }
  LIBC_ASSERT(false);
  __builtin_unreachable();
}

} // namespace

ErrorOr<ExprId> derivative(ExprId id, uint8_t c, ExprPool &pool,
                           uint8_t ctx_before) {
  DerivStack stack;
  DerivMemo memo;
  return derivative_impl(id, c, pool, ctx_before, stack, memo);
}

ErrorOr<ExprId> reverse_expr(ExprId root, ExprPool &pool) {
  if (!pool.is_valid_input(root))
    return Error(REG_BADPAT);
  ErrorOr<ExprId> leaf = try_reverse_leaf(root, pool);
  if (!leaf.has_value() || *leaf != INVALID_EXPR_ID)
    return leaf;

  const size_t orig_node_count = pool.size();
  LIBC_ASSERT(root != INVALID_EXPR_ID && root <= orig_node_count);

  // Memo table indexed by original ExprId, so that a sub-expression with
  // several parents is reversed once.  Only the tail of a Concat chain is
  // walked again by each chain that shares it.  Freed on return.
  static_assert(INVALID_EXPR_ID == 0);
  auto memo_alloc = make_unique<ExprId[]>(orig_node_count + 1);
  if (!memo_alloc)
    return Error(REG_ESPACE);
  cpp::unique_ptr<ExprId[]> memo = memo_alloc.take_unique();

  RevStack stack;
  ExprId cur = root;
  ExprId res = INVALID_EXPR_ID;
  do {
    while (res == INVALID_EXPR_ID) {
      LIBC_ASSERT(cur != INVALID_EXPR_ID && cur <= orig_node_count);
      if (memo[cur] != INVALID_EXPR_ID) {
        res = memo[cur];
        break;
      }
      ErrorOr<ExprId> cur_leaf = try_reverse_leaf(cur, pool);
      if (!cur_leaf.has_value())
        return cur_leaf;
      if (*cur_leaf != INVALID_EXPR_ID) {
        res = *cur_leaf;
        memo[cur] = res;
        break;
      }
      const Expr e = pool.get(cur);
      ExprId next_child = INVALID_EXPR_ID;
      ExprId initial_acc = INVALID_EXPR_ID;
      ExprId initial_tail = INVALID_EXPR_ID;
      // ExprPool interns children before their parent, so ids shrink on the way
      // down: every walk terminates and stack depth stays below MAX_NODE_LIMIT.
      switch (e.kind) {
      case ExprKind::Concat:
        LIBC_ASSERT(e.bin.left < cur && e.bin.right < cur);
        next_child = e.bin.left;
        initial_acc = EMPTY_STR_ID;
        initial_tail = e.bin.right;
        break;
      case ExprKind::Alt:
        LIBC_ASSERT(e.bin.left < cur && e.bin.right < cur);
        next_child = e.bin.left;
        break;
      case ExprKind::Star:
        LIBC_ASSERT(e.body < cur);
        next_child = e.body;
        break;
      case ExprKind::Repeat:
        LIBC_ASSERT(e.rep.body < cur);
        next_child = e.rep.body;
        break;
      case ExprKind::EmptySet:
      case ExprKind::EmptyStr:
      case ExprKind::Literal:
      case ExprKind::Anchor:
      case ExprKind::ByteSet:
        LIBC_ASSERT(false);
        __builtin_unreachable();
      }
      if (!stack.push(RevFrame(cur, initial_acc, initial_tail)))
        return Error(REG_ESPACE);
      cur = next_child;
    }

    while (!stack.empty() && res != INVALID_EXPR_ID) {
      RevFrame &frame = stack.top();
      const Expr pe = pool.get(frame.id);
      switch (pe.kind) {
      case ExprKind::Concat: {
        // Prepend each reversed atom onto frame.acc so a K-element
        // right-associated Concat chain builds K - 1 nodes in one stack frame.
        ErrorOr<ExprId> combined = pool.make_concat(res, frame.acc);
        if (!combined.has_value())
          return combined;
        if (frame.tail != INVALID_EXPR_ID) {
          const Expr te = pool.get(frame.tail);
          frame.acc = *combined;
          if (te.kind == ExprKind::Concat) {
            LIBC_ASSERT(te.bin.left < frame.tail && te.bin.right < frame.tail);
            cur = te.bin.left;
            frame.tail = te.bin.right;
          } else {
            cur = frame.tail;
            frame.tail = INVALID_EXPR_ID;
          }
          res = INVALID_EXPR_ID;
          continue;
        }
        res = *combined;
        break;
      }
      case ExprKind::Alt: {
        if (frame.acc == INVALID_EXPR_ID) {
          LIBC_ASSERT(res != INVALID_EXPR_ID);
          frame.acc = res;
          cur = pe.bin.right;
          res = INVALID_EXPR_ID;
          continue;
        }
        ErrorOr<ExprId> combined = pool.make_alt(frame.acc, res);
        if (!combined.has_value())
          return combined;
        res = *combined;
        break;
      }
      case ExprKind::Star: {
        ErrorOr<ExprId> combined = pool.make_star(res);
        if (!combined.has_value())
          return combined;
        res = *combined;
        break;
      }
      case ExprKind::Repeat: {
        ErrorOr<ExprId> combined =
            pool.make_repeat(res, pe.rep.min, pe.rep.max);
        if (!combined.has_value())
          return combined;
        res = *combined;
        break;
      }
      case ExprKind::EmptySet:
      case ExprKind::EmptyStr:
      case ExprKind::Literal:
      case ExprKind::Anchor:
      case ExprKind::ByteSet:
        LIBC_ASSERT(false);
        __builtin_unreachable();
      }
      memo[frame.id] = res;
      stack.pop();
    }
  } while (res == INVALID_EXPR_ID);
  LIBC_ASSERT(stack.empty() && res != INVALID_EXPR_ID);
  return res;
}

cpp::optional<MatchResult> try_match_warm(const RegexInternal &internal,
                                          cpp::string_view input, int eflags) {
  if (internal.root == EMPTY_SET_ID || internal.root == INVALID_EXPR_ID)
    return MatchResult::NoMatch;
  if (internal.has_prefix_byte &&
      skip_to_byte(input, 0, input.size(), internal.prefix_byte) >=
          input.size())
    return MatchResult::NoMatch;
  if (!internal.dfa_cache || !internal.dfa_cache->is_initialized())
    return cpp::nullopt;
  const uint8_t ua = internal.dfa_cache->anchor_mask();
  if ((ua & ~BASIC_ANCHORS_MASK) != 0 ||
      (ua != 0 && (internal.cflags & REG_NEWLINE) != 0))
    return cpp::nullopt;

  const uint8_t root_mask = internal.pool.get_base(internal.root).nullable_mask;
  if (input.empty()) {
    const uint8_t ctx0 =
        ctx_at(input, 0, internal.cflags, eflags) & BASIC_ANCHORS_MASK;
    return ((root_mask >> ctx0) & 1u) != 0 ? MatchResult::Match
                                           : MatchResult::NoMatch;
  }
  const uint8_t ctx0 =
      ((ua & ANCHOR_BOL) != 0 && (eflags & REG_NOTBOL) == 0) ? ANCHOR_BOL
                                                             : ANCHOR_NONE;
  if (((root_mask >> ctx0) & 1u) != 0)
    return MatchResult::Match;

  const DFACache &cache = *internal.dfa_cache;
  size_t pos = 0;
  uint16_t start_off = DFACache::UNCOMPUTED;
  uint16_t cur_off = DFACache::UNCOMPUTED;
  if (ctx0 == ANCHOR_BOL) {
    const uint16_t bol_tagged =
        cache.lookup(internal.root, DFACache::Mode::UnanchoredFwdBol);
    if (bol_tagged == DFACache::UNCOMPUTED)
      return cpp::nullopt;
    const uint16_t cell = cache.step(bol_tagged & DFACache::OFFSET_MASK,
                                     static_cast<uint8_t>(input[0]));
    if (cell == DFACache::UNCOMPUTED)
      return cpp::nullopt;
    if ((cell & DFACache::MATCH_BIT) != 0)
      return MatchResult::Match;
    cur_off = cell & DFACache::OFFSET_MASK;
    pos = 1;
    if ((cell & DFACache::SELF_LOOP_ACCEL_BIT) != 0)
      pos = skip_to_byte(input, pos, input.size(),
                         cache.accel_exit_byte_at(cur_off));
    if (internal.has_prefix_byte) {
      const uint16_t st =
          cache.lookup(internal.root, DFACache::Mode::UnanchoredFwd);
      if (st != DFACache::UNCOMPUTED)
        start_off = st & DFACache::OFFSET_MASK;
    }
  } else {
    const uint16_t start_tagged =
        cache.lookup(internal.root, DFACache::Mode::UnanchoredFwd);
    if (start_tagged == DFACache::UNCOMPUTED)
      return cpp::nullopt;
    start_off = start_tagged & DFACache::OFFSET_MASK;
    cur_off = start_off;
  }

  for (; pos < input.size();) {
    if (start_off != DFACache::UNCOMPUTED && cur_off == start_off &&
        internal.has_prefix_byte) {
      pos = skip_to_byte(input, pos, input.size(), internal.prefix_byte);
      if (pos >= input.size())
        break;
    }
    const uint16_t cell = cache.step(cur_off, static_cast<uint8_t>(input[pos]));
    if (LIBC_LIKELY(cell != DFACache::UNCOMPUTED &&
                    (cell & ~DFACache::OFFSET_MASK) == 0)) {
      cur_off = cell;
      ++pos;
      continue;
    }
    if ((cell & DFACache::SELF_LOOP_ACCEL_BIT) != 0) {
      cur_off = cell & DFACache::OFFSET_MASK;
      ++pos;
      pos = skip_to_byte(input, pos, input.size(),
                         cache.accel_exit_byte_at(cur_off));
      continue;
    }
    if ((cell & DFACache::MATCH_BIT) != 0)
      return MatchResult::Match;
    return cpp::nullopt;
  }
  if ((ua & ANCHOR_EOL) != 0 && (eflags & REG_NOTEOL) == 0 &&
      cache.is_eol_nullable_at(cur_off))
    return MatchResult::Match;
  return MatchResult::NoMatch;
}

cpp::optional<MatchResult> try_match_span_warm(const RegexInternal &internal,
                                               cpp::string_view input,
                                               MatchSpan &span, int) {
  if (internal.root == EMPTY_SET_ID || internal.root == INVALID_EXPR_ID)
    return MatchResult::NoMatch;
  if (internal.has_prefix_byte &&
      skip_to_byte(input, 0, input.size(), internal.prefix_byte) >=
          input.size())
    return MatchResult::NoMatch;
  if (!internal.dfa_cache || !internal.dfa_cache->is_initialized() ||
      internal.dfa_cache->anchor_mask() != 0)
    return cpp::nullopt;

  const DFACache &cache = *internal.dfa_cache;
  size_t first_end = 0;
  uint16_t active_off = 0;
  bool active_dead = true;
  if (internal.pool.get_base(internal.root).nullable_mask == NULLABLE_NEVER) {
    const uint16_t start_tagged =
        cache.lookup(internal.root, DFACache::Mode::UnanchoredFwd);
    if (start_tagged == DFACache::UNCOMPUTED)
      return cpp::nullopt;
    const uint16_t start_off = start_tagged & DFACache::OFFSET_MASK;
    uint16_t cur_off = start_off;
    bool found = false;
    for (size_t pos = 0; pos < input.size();) {
      if (cur_off == start_off && internal.has_prefix_byte) {
        pos = skip_to_byte(input, pos, input.size(), internal.prefix_byte);
        if (pos >= input.size())
          break;
      }
      const uint8_t c = static_cast<uint8_t>(input[pos]);
      const uint16_t cell = cache.step(cur_off, c);
      if (LIBC_LIKELY(cell != DFACache::UNCOMPUTED &&
                      (cell & ~DFACache::OFFSET_MASK) == 0)) {
        cur_off = cell;
        ++pos;
        continue;
      }
      if ((cell & DFACache::SELF_LOOP_ACCEL_BIT) != 0) {
        cur_off = cell & DFACache::OFFSET_MASK;
        ++pos;
        pos = skip_to_byte(input, pos, input.size(),
                           cache.accel_exit_byte_at(cur_off));
        continue;
      }
      if ((cell & DFACache::MATCH_BIT) != 0) {
        first_end = pos + 1;
        const uint16_t anch_from =
            cache.lookup(cache.expr_at(cur_off), DFACache::Mode::Anchored);
        if (anch_from == DFACache::UNCOMPUTED)
          return cpp::nullopt;
        const uint16_t act_cell =
            cache.step(anch_from & DFACache::OFFSET_MASK, c);
        if (act_cell == DFACache::UNCOMPUTED)
          return cpp::nullopt;
        active_off = act_cell & DFACache::OFFSET_MASK;
        active_dead = (act_cell & DFACache::DEAD_BIT) != 0;
        found = true;
        break;
      }
      return cpp::nullopt;
    }
    if (!found)
      return MatchResult::NoMatch;
  }

  size_t start = 0;
  if (first_end > 0) {
    size_t horizon = first_end;
    if (!active_dead) {
      if (cache.is_universal_star_at(active_off)) {
        horizon = input.size();
      } else {
        uint16_t cur_off = active_off;
        for (size_t pos = first_end; pos < input.size();) {
          const uint16_t cell =
              cache.step(cur_off, static_cast<uint8_t>(input[pos]));
          if (cell == DFACache::UNCOMPUTED)
            return cpp::nullopt;
          if ((cell & DFACache::SELF_LOOP_ACCEL_BIT) != 0) {
            cur_off = cell & DFACache::OFFSET_MASK;
            ++pos;
            pos = skip_to_byte(input, pos, input.size(),
                               cache.accel_exit_byte_at(cur_off));
            continue;
          }
          if ((cell & DFACache::MATCH_BIT) != 0)
            horizon = pos + 1;
          if ((cell & DFACache::DEAD_BIT) != 0)
            break;
          cur_off = cell & DFACache::OFFSET_MASK;
          ++pos;
        }
      }
    }

    start = first_end;
    ExprId rev_expr = internal.reversed_root;
    size_t pos = horizon;
    if (pos > first_end) {
      const uint16_t rev_tagged =
          cache.lookup(rev_expr, DFACache::Mode::UnanchoredRev);
      if (rev_tagged == DFACache::UNCOMPUTED)
        return cpp::nullopt;
      uint16_t cur_off = rev_tagged & DFACache::OFFSET_MASK;
      while (pos > first_end) {
        --pos;
        const uint16_t cell =
            cache.step(cur_off, static_cast<uint8_t>(input[pos]));
        if (cell == DFACache::UNCOMPUTED)
          return cpp::nullopt;
        cur_off = cell & DFACache::OFFSET_MASK;
      }
      rev_expr = cache.expr_at(cur_off);
    }
    if (pos > 0 && rev_expr != EMPTY_SET_ID && rev_expr != EMPTY_STR_ID) {
      const uint16_t rev_tagged =
          cache.lookup(rev_expr, DFACache::Mode::Anchored);
      if (rev_tagged == DFACache::UNCOMPUTED)
        return cpp::nullopt;
      uint16_t cur_off = rev_tagged & DFACache::OFFSET_MASK;
      while (pos > 0) {
        --pos;
        const uint16_t cell =
            cache.step(cur_off, static_cast<uint8_t>(input[pos]));
        if (cell == DFACache::UNCOMPUTED)
          return cpp::nullopt;
        if ((cell & DFACache::MATCH_BIT) != 0)
          start = pos;
        if ((cell & DFACache::DEAD_BIT) != 0)
          break;
        cur_off = cell & DFACache::OFFSET_MASK;
      }
    }
  }

  size_t end = start;
  size_t fwd_pos = start;
  ExprId fwd_cur = internal.root;
  // Fast-forward immutable Gen-0 leading literal chain read-only (matching
  // find_longest_end()).
  while (fwd_pos < input.size()) {
    const Expr fe = internal.pool.get_base(fwd_cur);
    if (fe.kind == ExprKind::Literal) {
      const uint8_t b = static_cast<uint8_t>(input[fwd_pos]);
      if (b == fe.lit.lo || b == fe.lit.hi) {
        ++fwd_pos;
        end = fwd_pos;
      }
      fwd_cur = EMPTY_SET_ID;
      break;
    }
    if (fe.kind == ExprKind::Concat) {
      const Expr le = internal.pool.get_base(fe.bin.left);
      if (le.kind == ExprKind::Literal) {
        const uint8_t b = static_cast<uint8_t>(input[fwd_pos]);
        if (b != le.lit.lo && b != le.lit.hi) {
          fwd_cur = EMPTY_SET_ID;
          break;
        }
        ++fwd_pos;
        fwd_cur = fe.bin.right;
        if (internal.pool.get_base(fwd_cur).nullable_mask != NULLABLE_NEVER)
          end = fwd_pos;
        continue;
      }
    }
    break;
  }
  if (fwd_pos < input.size() && fwd_cur != EMPTY_SET_ID &&
      fwd_cur != EMPTY_STR_ID) {
    const uint16_t fwd_tagged = cache.lookup(fwd_cur, DFACache::Mode::Anchored);
    if (fwd_tagged == DFACache::UNCOMPUTED)
      return cpp::nullopt;
    uint16_t cur_off = fwd_tagged & DFACache::OFFSET_MASK;
    if (cache.is_universal_star_at(cur_off)) {
      end = input.size();
    } else if ((fwd_tagged & DFACache::DEAD_BIT) == 0) {
      if ((fwd_tagged & DFACache::SELF_LOOP_ACCEL_BIT) != 0)
        fwd_pos = skip_to_byte(input, fwd_pos, input.size(),
                               cache.accel_exit_byte_at(cur_off));
      for (size_t pos = fwd_pos; pos < input.size();) {
        const uint16_t cell =
            cache.step(cur_off, static_cast<uint8_t>(input[pos]));
        if (cell == DFACache::UNCOMPUTED)
          return cpp::nullopt;
        if ((cell & DFACache::SELF_LOOP_ACCEL_BIT) != 0) {
          cur_off = cell & DFACache::OFFSET_MASK;
          ++pos;
          pos = skip_to_byte(input, pos, input.size(),
                             cache.accel_exit_byte_at(cur_off));
          continue;
        }
        const uint16_t next_off = cell & DFACache::OFFSET_MASK;
        if ((cell & DFACache::MATCH_BIT) != 0) {
          end = pos + 1;
          if (LIBC_UNLIKELY(cache.is_universal_star_at(next_off))) {
            end = input.size();
            break;
          }
        }
        if ((cell & DFACache::DEAD_BIT) != 0)
          break;
        cur_off = next_off;
        ++pos;
      }
    }
  }

  span = {start, end};
  return MatchResult::Match;
}

FastMatchStatus match_fast(ExprPool &pool, const ExprId pattern,
                           cpp::string_view input, int cflags, int eflags,
                           DFACache *dfa_cache) {
  DerivStack stack;
  DerivMemo memo;
  MatchCtx mc{pool, input, stack, memo, dfa_cache, cflags, eflags, 0};
  return find_first_match_end(mc, pattern, /*need_active_state=*/false).status;
}

FastMatchStatus match_fast(RegexInternal &internal, cpp::string_view input,
                           int eflags) {
  DerivStack stack;
  DerivMemo memo;
  MatchCtx mc{internal.pool,
              input,
              stack,
              memo,
              ensure_dfa_cache(internal),
              internal.cflags,
              eflags,
              0,
              internal.has_prefix_byte,
              internal.prefix_byte};
  return find_first_match_end(mc, internal.root, /*need_active_state=*/false)
      .status;
}

LIBC_NOINLINE MatchResult match_antimirov(const ExprPool &pool,
                                          const ExprId pattern,
                                          cpp::string_view input, int cflags,
                                          int eflags) {
  if (pattern == EMPTY_SET_ID || pattern == INVALID_EXPR_ID)
    return MatchResult::NoMatch;
  LIBC_ASSERT(pool.is_frozen());
  AntimirovNFA nfa;
  if (!nfa.compile(pool, pattern))
    return MatchResult::OutOfMemory;
  auto runner = make_unique<AntimirovRunner>();
  if (!runner || !runner->init(nfa))
    return MatchResult::OutOfMemory;
  size_t end_pos = 0;
  return antimirov_find_first_match_end(pool, nfa, *runner, pattern, input,
                                        cflags, eflags, end_pos);
}

LIBC_NOINLINE MatchResult match_antimirov(RegexInternal &internal,
                                          cpp::string_view input, int eflags) {
  if (internal.root == EMPTY_SET_ID || internal.root == INVALID_EXPR_ID)
    return MatchResult::NoMatch;
  LIBC_ASSERT(internal.pool.is_frozen());
  const AntimirovNFA *nfa =
      get_or_compile_antimirov(internal, /*reversed=*/false);
  if (!nfa)
    return MatchResult::OutOfMemory;
  auto runner = make_unique<AntimirovRunner>();
  if (!runner || !runner->init(*nfa))
    return MatchResult::OutOfMemory;
  size_t end_pos = 0;
  return antimirov_find_first_match_end(internal.pool, *nfa, *runner,
                                        internal.root, input, internal.cflags,
                                        eflags, end_pos);
}

MatchResult match(ExprPool &pool, const ExprId pattern, cpp::string_view input,
                  int cflags, int eflags) {
  FastMatchStatus st = match_fast(pool, pattern, input, cflags, eflags);
  if (st == FastMatchStatus::FallbackNFA)
    return match_antimirov(pool, pattern, input, cflags, eflags);
  return fast_status_to_result(st);
}

MatchResult match(RegexInternal &internal, cpp::string_view input, int eflags) {
  FastMatchStatus st = match_fast(internal, input, eflags);
  if (st == FastMatchStatus::FallbackNFA)
    return match_antimirov(internal, input, eflags);
  return fast_status_to_result(st);
}

FastMatchStatus match_span_fast(ExprPool &pool, const ExprId pattern,
                                const ExprId reversed_pattern,
                                cpp::string_view input, MatchSpan &span,
                                int cflags, int eflags, DFACache *dfa_cache) {
  LIBC_ASSERT(pool.is_valid_input(reversed_pattern));

  DerivStack stack;
  DerivMemo memo;
  MatchCtx mc{pool, input, stack, memo, dfa_cache, cflags, eflags, 0};
  const FirstMatchEnd first =
      find_first_match_end(mc, pattern, /*need_active_state=*/true);
  if (first.status != FastMatchStatus::Match)
    return first.status;

  size_t start = 0;
  if (first.end_pos > 0) {
    size_t horizon = 0;
    FastMatchStatus st = find_match_horizon(
        mc, first.active_state, first.end_pos, first.end_ctx, horizon);
    if (st != FastMatchStatus::Match)
      return st;
    st = find_leftmost_start(mc, reversed_pattern, first.end_pos, horizon,
                             start);
    if (st != FastMatchStatus::Match)
      return st;
  }

  size_t end = 0;
  FastMatchStatus st = find_longest_end(mc, pattern, start, end);
  if (st != FastMatchStatus::Match)
    return st;

  span = {start, end};
  return FastMatchStatus::Match;
}

FastMatchStatus match_span_fast(RegexInternal &internal, cpp::string_view input,
                                MatchSpan &span, int eflags) {
  LIBC_ASSERT(internal.pool.is_valid_input(internal.reversed_root));
  DerivStack stack;
  DerivMemo memo;
  MatchCtx mc{internal.pool,
              input,
              stack,
              memo,
              ensure_dfa_cache(internal),
              internal.cflags,
              eflags,
              0,
              internal.has_prefix_byte,
              internal.prefix_byte};
  const FirstMatchEnd first =
      find_first_match_end(mc, internal.root, /*need_active_state=*/true);
  if (first.status != FastMatchStatus::Match)
    return first.status;

  size_t start = 0;
  if (first.end_pos > 0) {
    size_t horizon = 0;
    FastMatchStatus st = find_match_horizon(
        mc, first.active_state, first.end_pos, first.end_ctx, horizon);
    if (st != FastMatchStatus::Match)
      return st;
    st = find_leftmost_start(mc, internal.reversed_root, first.end_pos, horizon,
                             start);
    if (st != FastMatchStatus::Match)
      return st;
  }

  size_t end = 0;
  FastMatchStatus st = find_longest_end(mc, internal.root, start, end);
  if (st != FastMatchStatus::Match)
    return st;

  span = {start, end};
  return FastMatchStatus::Match;
}

LIBC_NOINLINE MatchResult match_span_antimirov(
    const ExprPool &pool, const ExprId pattern, const ExprId reversed_pattern,
    cpp::string_view input, MatchSpan &span, int cflags, int eflags) {
  if (pattern == EMPTY_SET_ID || pattern == INVALID_EXPR_ID)
    return MatchResult::NoMatch;
  LIBC_ASSERT(pool.is_frozen());
  AntimirovNFA fwd_nfa;
  if (!fwd_nfa.compile(pool, pattern))
    return MatchResult::OutOfMemory;
  auto runner = make_unique<AntimirovRunner>();
  if (!runner || !runner->init(fwd_nfa))
    return MatchResult::OutOfMemory;

  size_t first_end = 0;
  MatchResult res = antimirov_find_first_match_end(
      pool, fwd_nfa, *runner, pattern, input, cflags, eflags, first_end);
  if (res != MatchResult::Match)
    return res;

  size_t start = 0;
  if (first_end > 0) {
    const size_t horizon = antimirov_find_match_horizon(
        pool, fwd_nfa, *runner, input, first_end, cflags, eflags);
    AntimirovNFA rev_nfa;
    if (!rev_nfa.compile(pool, reversed_pattern))
      return MatchResult::OutOfMemory;
    res = antimirov_find_leftmost_start(pool, rev_nfa, input, first_end,
                                        horizon, cflags, eflags, start);
    if (res != MatchResult::Match)
      return res;
  }

  const size_t end = antimirov_find_longest_end(pool, fwd_nfa, *runner, input,
                                                start, cflags, eflags);
  span = {start, end};
  return MatchResult::Match;
}

LIBC_NOINLINE MatchResult match_span_antimirov(RegexInternal &internal,
                                               cpp::string_view input,
                                               MatchSpan &span, int eflags) {
  if (internal.root == EMPTY_SET_ID || internal.root == INVALID_EXPR_ID)
    return MatchResult::NoMatch;
  LIBC_ASSERT(internal.pool.is_frozen());
  const AntimirovNFA *fwd_nfa =
      get_or_compile_antimirov(internal, /*reversed=*/false);
  if (!fwd_nfa)
    return MatchResult::OutOfMemory;
  auto runner = make_unique<AntimirovRunner>();
  if (!runner || !runner->init(*fwd_nfa))
    return MatchResult::OutOfMemory;

  size_t first_end = 0;
  MatchResult res = antimirov_find_first_match_end(
      internal.pool, *fwd_nfa, *runner, internal.root, input, internal.cflags,
      eflags, first_end);
  if (res != MatchResult::Match)
    return res;

  size_t start = 0;
  if (first_end > 0) {
    const size_t horizon =
        antimirov_find_match_horizon(internal.pool, *fwd_nfa, *runner, input,
                                     first_end, internal.cflags, eflags);
    const AntimirovNFA *rev_nfa =
        get_or_compile_antimirov(internal, /*reversed=*/true);
    if (!rev_nfa)
      return MatchResult::OutOfMemory;
    res =
        antimirov_find_leftmost_start(internal.pool, *rev_nfa, input, first_end,
                                      horizon, internal.cflags, eflags, start);
    if (res != MatchResult::Match)
      return res;
  }

  const size_t end = antimirov_find_longest_end(
      internal.pool, *fwd_nfa, *runner, input, start, internal.cflags, eflags);
  span = {start, end};
  return MatchResult::Match;
}

MatchResult match_span(ExprPool &pool, const ExprId pattern,
                       const ExprId reversed_pattern, cpp::string_view input,
                       MatchSpan &span, int cflags, int eflags) {
  FastMatchStatus st = match_span_fast(pool, pattern, reversed_pattern, input,
                                       span, cflags, eflags);
  if (st == FastMatchStatus::FallbackNFA)
    return match_span_antimirov(pool, pattern, reversed_pattern, input, span,
                                cflags, eflags);
  return fast_status_to_result(st);
}

MatchResult match_span(RegexInternal &internal, cpp::string_view input,
                       MatchSpan &span, int eflags) {
  FastMatchStatus st = match_span_fast(internal, input, span, eflags);
  if (st == FastMatchStatus::FallbackNFA)
    return match_span_antimirov(internal, input, span, eflags);
  return fast_status_to_result(st);
}

bool AntimirovNFA::alloc_state(uint32_t &out_id) {
  if (num_states >= MAX_ANTIMIROV_STATES)
    return false;
  if (num_states == cap) {
    const size_t new_cap = (cap == 0)
                               ? INITIAL_NFA_CAPACITY
                               : cpp::min<size_t>(static_cast<size_t>(cap) * 2,
                                                  MAX_ANTIMIROV_STATES);
    auto buf = make_unique<NfaState[]>(new_cap);
    if (!buf)
      return false;
    for (uint32_t i = 0; i < num_states; ++i)
      buf[i] = states[i];
    states = buf.take_unique();
    cap = static_cast<uint32_t>(new_cap);
  }
  out_id = num_states;
  ++num_states;
  return true;
}

bool AntimirovNFA::compile(const ExprPool &pool, ExprId root) {
  const size_t init_cap = cpp::min<size_t>(
      MAX_ANTIMIROV_STATES,
      cpp::max<size_t>(INITIAL_NFA_CAPACITY,
                       static_cast<size_t>(pool.base_size()) + 2));
  auto init_buf = make_unique<NfaState[]>(init_cap);
  if (!init_buf)
    return false;
  states = init_buf.take_unique();
  cap = static_cast<uint32_t>(init_cap);

  if (!alloc_state(start) || !alloc_state(accept))
    return false;
  states[accept] = NfaState::make_accept();

  FrameStack<CompileTask, 8, MAX_ANTIMIROV_STATES> tasks;
  if (!tasks.push(CompileTask(root, start, accept)))
    return false;

  while (!tasks.empty()) {
    const CompileTask t = tasks.top();
    tasks.pop();
    const Expr e = pool.get_base(t.id);
    switch (e.kind) {
    case ExprKind::EmptySet:
      states[t.entry] = NfaState{};
      break;
    case ExprKind::EmptyStr:
      states[t.entry] = NfaState::make_anchor(ANCHOR_NONE, t.exit);
      break;
    case ExprKind::Literal:
      states[t.entry] = NfaState::make_literal(e.lit.lo, e.lit.hi, t.exit);
      break;
    case ExprKind::ByteSet:
      states[t.entry] = NfaState::make_byte_set(e.byte_set_id, t.exit);
      break;
    case ExprKind::Anchor:
      states[t.entry] = NfaState::make_anchor(e.anchor_mask, t.exit);
      break;
    case ExprKind::Concat: {
      uint32_t mid = 0;
      if (!alloc_state(mid))
        return false;
      // Push right before left so right-associated Concat chains stay O(1)
      // stack depth.
      if (!tasks.push(CompileTask(e.bin.right, mid, t.exit)) ||
          !tasks.push(CompileTask(e.bin.left, t.entry, mid)))
        return false;
      break;
    }
    case ExprKind::Alt: {
      uint32_t l_en = 0;
      uint32_t r_en = 0;
      if (!alloc_state(l_en) || !alloc_state(r_en))
        return false;
      states[t.entry] = NfaState::make_split(l_en, r_en);
      if (!tasks.push(CompileTask(e.bin.right, r_en, t.exit)) ||
          !tasks.push(CompileTask(e.bin.left, l_en, t.exit)))
        return false;
      break;
    }
    case ExprKind::Star: {
      uint32_t b_en = 0;
      if (!alloc_state(b_en))
        return false;
      states[t.entry] = NfaState::make_split(b_en, t.exit);
      if (!tasks.push(CompileTask(e.body, b_en, t.entry)))
        return false;
      break;
    }
    case ExprKind::Repeat: {
      if (e.rep.max == 0) {
        states[t.entry] = NfaState::make_anchor(ANCHOR_NONE, t.exit);
        break;
      }
      const Expr be = pool.get_base(e.rep.body);
      const uint16_t lim = (e.rep.max == REPEAT_INF) ? e.rep.min : e.rep.max;
      if (is_char_matcher(be.kind) && lim <= 255) {
        const uint16_t idx = num_bvs;
        ++num_bvs;
        if (be.kind == ExprKind::Literal) {
          states[t.entry] = NfaState::make_bv_lit(
              be.lit.lo, be.lit.hi, static_cast<uint8_t>(e.rep.min), e.rep.max,
              idx, t.exit);
        } else {
          states[t.entry] = NfaState::make_bv_set(
              be.byte_set_id, static_cast<uint8_t>(e.rep.min), e.rep.max, idx,
              t.exit);
        }
        break;
      }
      // Compound or >255 Repeat: unroll iteratively up to MAX_ANTIMIROV_STATES.
      uint32_t cur = t.entry;
      for (uint16_t i = 0; i < e.rep.min; ++i) {
        uint32_t next_node = t.exit;
        if (i + 1 < e.rep.min || e.rep.max != e.rep.min) {
          if (!alloc_state(next_node))
            return false;
        }
        if (!tasks.push(CompileTask(e.rep.body, cur, next_node)))
          return false;
        cur = next_node;
      }
      if (e.rep.max == REPEAT_INF) {
        uint32_t b_en = 0;
        if (!alloc_state(b_en))
          return false;
        states[cur] = NfaState::make_split(b_en, t.exit);
        if (!tasks.push(CompileTask(e.rep.body, b_en, cur)))
          return false;
      } else if (e.rep.max > e.rep.min) {
        for (uint16_t i = e.rep.min; i < e.rep.max; ++i) {
          uint32_t b_en = 0;
          if (!alloc_state(b_en))
            return false;
          states[cur] = NfaState::make_split(b_en, t.exit);
          uint32_t next_node = t.exit;
          if (i + 1 < e.rep.max) {
            if (!alloc_state(next_node))
              return false;
          }
          if (!tasks.push(CompileTask(e.rep.body, b_en, next_node)))
            return false;
          cur = next_node;
        }
      }
      break;
    }
    }
  }
  return true;
}

} // namespace regex
} // namespace LIBC_NAMESPACE_DECL
