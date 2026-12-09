//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
///
/// \file
/// Parse tree and span-restricted POSIX submatch extraction implementation.
///
//===----------------------------------------------------------------------===//

#include "src/__support/regex/regex_submatch.h"

#include "hdr/regex_macros.h"
#include "hdr/stdint_proxy.h"
#include "hdr/types/regmatch_t.h"
#include "hdr/types/regoff_t.h"
#include "hdr/types/size_t.h"
#include "src/__support/CPP/algorithm.h"
#include "src/__support/CPP/limits.h"
#include "src/__support/CPP/span.h"
#include "src/__support/CPP/string_view.h"
#include "src/__support/CPP/unique_ptr.h"
#include "src/__support/CPP/utility.h"
#include "src/__support/checked_ptr.h"
#include "src/__support/error_or.h"
#include "src/__support/libc_assert.h"
#include "src/__support/macros/config.h"
#include "src/__support/math_extras.h"
#include "src/__support/regex/regex_ast.h"
#include "src/__support/regex/regex_expr_pool.h"

namespace LIBC_NAMESPACE_DECL {
namespace regex {

namespace {

constexpr uint16_t INVALID_RANK = UINT16_MAX;
constexpr uint32_t INVALID_STATE = UINT32_MAX;
constexpr int32_t UNSET_TAG = -1;
constexpr size_t MAX_NFA_STATES = 2048;
constexpr size_t MAX_SUBMATCH_BYTES = 256 * 1024;
constexpr size_t MAX_HNODES = 4096;

constexpr uint16_t saturate_fixed_add(uint16_t a, uint16_t b) {
  if (a == VARIABLE_LEN || b == VARIABLE_LEN)
    return VARIABLE_LEN;
  uint32_t sum = static_cast<uint32_t>(a) + static_cast<uint32_t>(b);
  return sum >= VARIABLE_LEN ? VARIABLE_LEN : static_cast<uint16_t>(sum);
}

constexpr uint16_t saturate_fixed_mul(uint16_t a, uint16_t b) {
  if (a == VARIABLE_LEN || b == VARIABLE_LEN)
    return VARIABLE_LEN;
  uint32_t prod = static_cast<uint32_t>(a) * static_cast<uint32_t>(b);
  return prod >= VARIABLE_LEN ? VARIABLE_LEN : static_cast<uint16_t>(prod);
}

constexpr void merge_group_ranges(const SubmatchNode &l, const SubmatchNode &r,
                                  uint16_t &out_first, uint16_t &out_last) {
  if (l.has_groups() && r.has_groups()) {
    out_first = cpp::min(l.group_first, r.group_first);
    out_last = cpp::max(l.group_last, r.group_last);
  } else if (l.has_groups()) {
    out_first = l.group_first;
    out_last = l.group_last;
  } else {
    out_first = r.group_first;
    out_last = r.group_last;
  }
}

// Growable heap buffer with mul_overflow-guarded capacity doubling and strict
// byte-budget enforcement.  Deleted moves prevent stale capacity aliasing.
template <typename T> struct BoundedVec {
  cpp::unique_ptr<T[]> data;
  size_t len = 0;
  size_t cap = 0;

  BoundedVec() = default;
  BoundedVec(BoundedVec &&) = delete;
  BoundedVec &operator=(BoundedVec &&) = delete;

  bool reserve(size_t need, size_t max_elems) {
    if (need <= cap)
      return true;
    if (need > max_elems)
      return false;
    size_t new_cap = cap == 0 ? 16 : cap;
    while (new_cap < need) {
      if (mul_overflow(new_cap, size_t(2), new_cap)) {
        new_cap = max_elems;
        break;
      }
      if (new_cap > max_elems)
        new_cap = max_elems;
    }
    size_t byte_size = 0;
    if (mul_overflow(new_cap, sizeof(T), byte_size) ||
        byte_size > MAX_SUBMATCH_BYTES)
      return false;
    auto buf = make_unique_for_overwrite<T[]>(new_cap);
    if (!buf)
      return false;
    for (size_t i = 0; i < len; ++i)
      buf[i] = data[i];
    data = buf.take_unique();
    cap = new_cap;
    return true;
  }

  bool push(const T &v, size_t max_elems) {
    if (len == cap && !reserve(len + 1, max_elems))
      return false;
    data[len] = v;
    ++len;
    return true;
  }

  T pop() {
    LIBC_ASSERT(len > 0);
    --len;
    return data[len];
  }

  void clear() { len = 0; }
  bool empty() const { return len == 0; }
  T &operator[](size_t i) { return data[i]; }
  const T &operator[](size_t i) const { return data[i]; }
};

// Fixed-length fast path: computes every group's offset iteratively in O(nodes)
// without constructing or simulating an NFA.
MatchResult extract_fixed_submatches(const SubmatchTree &tree, MatchSpan span,
                                     regoff_t base_offset,
                                     cpp::span<regmatch_t> pmatch) {
  struct FixedFrame {
    SubmatchId id;
    size_t offset;
  };
  BoundedVec<FixedFrame> work;
  if (!work.push({tree.root(), 0}, SubmatchTree::MAX_NODES))
    return MatchResult::OutOfMemory;

  while (!work.empty()) {
    FixedFrame f = work.pop();
    const SubmatchNode &n = tree.get(f.id);
    if (!n.has_groups())
      continue;
    switch (n.kind) {
    case SubmatchKind::Group: {
      const size_t g = n.b;
      if (g < pmatch.size()) {
        const regoff_t so =
            base_offset + static_cast<regoff_t>(span.start + f.offset);
        pmatch[g].rm_so = so;
        pmatch[g].rm_eo = so + static_cast<regoff_t>(n.fixed_len);
      }
      if (!work.push({n.a, f.offset}, SubmatchTree::MAX_NODES))
        return MatchResult::OutOfMemory;
      break;
    }
    case SubmatchKind::Concat: {
      const SubmatchNode &l = tree.get(n.a);
      if (tree.get(n.b).has_groups()) {
        if (!work.push({n.b, f.offset + l.fixed_len}, SubmatchTree::MAX_NODES))
          return MatchResult::OutOfMemory;
      }
      if (l.has_groups()) {
        if (!work.push({n.a, f.offset}, SubmatchTree::MAX_NODES))
          return MatchResult::OutOfMemory;
      }
      break;
    }
    case SubmatchKind::Repeat: {
      const uint16_t min_rep = n.rep_min();
      LIBC_ASSERT(min_rep == n.rep_max());
      if (min_rep > 0) {
        const uint16_t body_len = tree.get(n.a).fixed_len;
        const size_t last_off =
            f.offset + static_cast<size_t>(min_rep - 1) * body_len;
        if (!work.push({n.a, last_off}, SubmatchTree::MAX_NODES))
          return MatchResult::OutOfMemory;
      }
      break;
    }
    case SubmatchKind::EmptySet:
    case SubmatchKind::EmptyStr:
    case SubmatchKind::Literal:
    case SubmatchKind::ByteSet:
    case SubmatchKind::Anchor:
    case SubmatchKind::Alt:
      // Fixed-length Alt nodes never enclose groups.
      LIBC_ASSERT(false);
      break;
    }
  }
  return MatchResult::Match;
}

// =============================================================================
// Tagged NFA + Okui-Suzuki History-Tree Precedence Engine
// =============================================================================

enum class NfaOp : uint8_t {
  Dead,
  Match,
  Literal,
  ByteSet,
  Anchor,
  Jump,
  Split,
  TagOpen,
  TagClose,
  ResetGroups,
  IterEnter,
  IterExit,
};

struct NfaState {
  NfaOp op = NfaOp::Dead;
  uint8_t aux = 0; // is_first for IterEnter; lit_hi for Literal; anchor_mask
  uint16_t rank = INVALID_RANK;
  uint32_t out1 = INVALID_STATE;
  uint32_t out2 = INVALID_STATE;
  // ByteSet id, lit_lo, group_id | (reset_hi << 16), or
  // reset_lo | (reset_hi << 16).
  uint32_t val = 0;
};
static_assert(sizeof(NfaState) == 16);

enum class HEventKind : uint8_t {
  Open,
  Close,
  AltLeft,
  AltRight,
  IterFirst,
  IterNext,
};

struct HNode {
  int32_t parent;
  uint32_t pos;
  uint16_t rank;
  HEventKind kind;
  uint8_t pad;
};
static_assert(sizeof(HNode) == 12);

// Assigns pre-order DFS ranks (parent < left child < right child) iteratively.
bool assign_preorder_ranks(const SubmatchTree &tree,
                           cpp::unique_ptr<uint16_t[]> &ranks) {
  const size_t n = tree.size();
  auto arr = make_unique_for_overwrite<uint16_t[]>(n);
  if (!arr)
    return false;
  for (size_t i = 0; i < n; ++i)
    arr[i] = INVALID_RANK;

  BoundedVec<SubmatchId> stk;
  if (!stk.push(tree.root(), SubmatchTree::MAX_NODES))
    return false;
  uint16_t next_rank = 0;
  while (!stk.empty()) {
    const SubmatchId id = stk.pop();
    arr[id] = next_rank;
    ++next_rank;
    const SubmatchNode &node = tree.get(id);
    switch (node.kind) {
    case SubmatchKind::Concat:
    case SubmatchKind::Alt:
      if (!stk.push(node.b, SubmatchTree::MAX_NODES) ||
          !stk.push(node.a, SubmatchTree::MAX_NODES))
        return false;
      break;
    case SubmatchKind::Repeat:
    case SubmatchKind::Group:
      if (!stk.push(node.a, SubmatchTree::MAX_NODES))
        return false;
      break;
    case SubmatchKind::EmptySet:
    case SubmatchKind::EmptyStr:
    case SubmatchKind::Literal:
    case SubmatchKind::ByteSet:
    case SubmatchKind::Anchor:
      break;
    }
  }
  ranks = arr.take_unique();
  return true;
}

struct SubmatchNFA {
  BoundedVec<NfaState> states;
  uint32_t start = INVALID_STATE;
  uint32_t match = INVALID_STATE;

  bool add_state(const NfaState &st, uint32_t &out_id) {
    if (states.len >= MAX_NFA_STATES)
      return false;
    out_id = static_cast<uint32_t>(states.len);
    return states.push(st, MAX_NFA_STATES);
  }
};

// Patch destination for continuation-passing iterative NFA compilation.
struct PatchSlot {
  uint32_t state_idx; // INVALID_STATE means patch nfa.start
  bool is_out2;

  void apply(SubmatchNFA &nfa, uint32_t target) const {
    if (state_idx == INVALID_STATE)
      nfa.start = target;
    else if (is_out2)
      nfa.states[state_idx].out2 = target;
    else
      nfa.states[state_idx].out1 = target;
  }
};

struct CompileTask {
  SubmatchId node_id;
  uint32_t next_state;
  PatchSlot entry_patch;
};

// Compiles SubmatchTree into a bounded Tagged NFA iteratively.
bool compile_submatch_nfa(const SubmatchTree &tree, const uint16_t *ranks,
                          SubmatchNFA &nfa) {
  NfaState match_st{};
  match_st.op = NfaOp::Match;
  if (!nfa.add_state(match_st, nfa.match))
    return false;

  BoundedVec<CompileTask> tasks;
  if (!tasks.push({tree.root(), nfa.match, {INVALID_STATE, false}},
                  MAX_NFA_STATES))
    return false;

  auto emit_reset = [&](uint16_t g_first, uint16_t g_last, uint32_t next,
                        uint32_t &out_id) -> bool {
    if (g_first == 0) {
      out_id = next;
      return true;
    }
    NfaState rst{};
    rst.op = NfaOp::ResetGroups;
    rst.out1 = next;
    rst.val = static_cast<uint32_t>(g_first) |
              (static_cast<uint32_t>(g_last) << 16);
    return nfa.add_state(rst, out_id);
  };

  auto emit_tag_close = [&](uint16_t rank, uint16_t group_id, uint32_t next,
                            uint32_t &out_id) -> bool {
    NfaState tc{};
    tc.op = NfaOp::TagClose;
    tc.rank = rank;
    tc.out1 = next;
    tc.val = group_id;
    return nfa.add_state(tc, out_id);
  };

  while (!tasks.empty()) {
    CompileTask task = tasks.pop();
    const SubmatchNode &node = tree.get(task.node_id);
    const uint16_t rank = ranks[task.node_id];

    switch (node.kind) {
    case SubmatchKind::EmptySet: {
      NfaState st{};
      st.op = NfaOp::Dead;
      uint32_t sid = INVALID_STATE;
      if (!nfa.add_state(st, sid))
        return false;
      task.entry_patch.apply(nfa, sid);
      break;
    }
    case SubmatchKind::EmptyStr:
      task.entry_patch.apply(nfa, task.next_state);
      break;
    case SubmatchKind::Literal: {
      NfaState st{};
      st.op = NfaOp::Literal;
      st.val = node.lit_lo();
      st.aux = node.lit_hi();
      st.out1 = task.next_state;
      uint32_t sid = INVALID_STATE;
      if (!nfa.add_state(st, sid))
        return false;
      task.entry_patch.apply(nfa, sid);
      break;
    }
    case SubmatchKind::ByteSet: {
      NfaState st{};
      st.op = NfaOp::ByteSet;
      st.val = node.a;
      st.out1 = task.next_state;
      uint32_t sid = INVALID_STATE;
      if (!nfa.add_state(st, sid))
        return false;
      task.entry_patch.apply(nfa, sid);
      break;
    }
    case SubmatchKind::Anchor: {
      NfaState st{};
      st.op = NfaOp::Anchor;
      st.aux = static_cast<uint8_t>(node.a);
      st.out1 = task.next_state;
      uint32_t sid = INVALID_STATE;
      if (!nfa.add_state(st, sid))
        return false;
      task.entry_patch.apply(nfa, sid);
      break;
    }
    case SubmatchKind::Group: {
      const uint16_t gid = static_cast<uint16_t>(node.b);
      uint32_t close_s = INVALID_STATE;
      if (!emit_tag_close(rank, gid, task.next_state, close_s))
        return false;
      NfaState open_st{};
      open_st.op = NfaOp::TagOpen;
      open_st.rank = rank;
      // Pack group_id and enclosed group_last so re-entering a parent group
      // resets any inner groups from a prior repetition iteration.
      open_st.val = static_cast<uint32_t>(gid) |
                    (static_cast<uint32_t>(node.group_last) << 16);
      uint32_t open_s = INVALID_STATE;
      if (!nfa.add_state(open_st, open_s))
        return false;
      task.entry_patch.apply(nfa, open_s);
      if (!tasks.push({node.a, close_s, {open_s, false}}, MAX_NFA_STATES))
        return false;
      break;
    }
    case SubmatchKind::Concat: {
      const SubmatchNode &l = tree.get(node.a);
      // Record a boundary close tag after any variable-length non-Group left
      // operand so left-associative Concat maximises the left subtree's length.
      NfaState mid_st{};
      if (l.kind != SubmatchKind::Group && l.fixed_len == VARIABLE_LEN) {
        mid_st.op = NfaOp::TagClose;
        mid_st.rank = ranks[node.a];
      } else {
        mid_st.op = NfaOp::Jump;
      }
      uint32_t mid_s = INVALID_STATE;
      if (!nfa.add_state(mid_st, mid_s))
        return false;
      if (!tasks.push({node.b, task.next_state, {mid_s, false}},
                      MAX_NFA_STATES) ||
          !tasks.push({node.a, mid_s, task.entry_patch}, MAX_NFA_STATES))
        return false;
      break;
    }
    case SubmatchKind::Alt: {
      const SubmatchNode &l = tree.get(node.a);
      const SubmatchNode &r = tree.get(node.b);
      NfaState sp_st{};
      sp_st.op = NfaOp::Split;
      sp_st.rank = rank;
      uint32_t sp_s = INVALID_STATE;
      if (!nfa.add_state(sp_st, sp_s))
        return false;
      task.entry_patch.apply(nfa, sp_s);

      PatchSlot left_patch{sp_s, false};
      if (r.has_groups()) {
        NfaState rst{};
        rst.op = NfaOp::ResetGroups;
        rst.val = static_cast<uint32_t>(r.group_first) |
                  (static_cast<uint32_t>(r.group_last) << 16);
        uint32_t rst_s = INVALID_STATE;
        if (!nfa.add_state(rst, rst_s))
          return false;
        nfa.states[sp_s].out1 = rst_s;
        left_patch = {rst_s, false};
      }
      PatchSlot right_patch{sp_s, true};
      if (l.has_groups()) {
        NfaState rst{};
        rst.op = NfaOp::ResetGroups;
        rst.val = static_cast<uint32_t>(l.group_first) |
                  (static_cast<uint32_t>(l.group_last) << 16);
        uint32_t rst_s = INVALID_STATE;
        if (!nfa.add_state(rst, rst_s))
          return false;
        nfa.states[sp_s].out2 = rst_s;
        right_patch = {rst_s, false};
      }
      if (!tasks.push({node.b, task.next_state, right_patch}, MAX_NFA_STATES) ||
          !tasks.push({node.a, task.next_state, left_patch}, MAX_NFA_STATES))
        return false;
      break;
    }
    case SubmatchKind::Repeat: {
      const SubmatchId body_id = node.a;
      const SubmatchNode &body = tree.get(body_id);
      const uint16_t body_rank = ranks[body_id];
      const uint16_t min_rep = node.rep_min();
      const uint16_t max_rep = node.rep_max();
      const bool need_body_close =
          body.kind != SubmatchKind::Group && body.fixed_len == VARIABLE_LEN;

      // Always tag the exit of the whole Repeat at rank so the entire
      // repetition maximises its total length before individual iterations.
      uint32_t rep_exit = INVALID_STATE;
      if (!emit_tag_close(rank, 0, task.next_state, rep_exit))
        return false;

      if (max_rep == 0) {
        uint32_t bypass = INVALID_STATE;
        if (!emit_reset(body.group_first, body.group_last, rep_exit, bypass))
          return false;
        task.entry_patch.apply(nfa, bypass);
        break;
      }

      if (min_rep == 0 && max_rep == 1) {
        NfaState sp_st{};
        sp_st.op = NfaOp::Split;
        sp_st.rank = INVALID_RANK;
        uint32_t sp_s = INVALID_STATE;
        if (!nfa.add_state(sp_st, sp_s))
          return false;
        uint32_t bypass = INVALID_STATE;
        if (!emit_reset(body.group_first, body.group_last, rep_exit, bypass))
          return false;
        nfa.states[sp_s].out2 = bypass;
        task.entry_patch.apply(nfa, sp_s);
        uint32_t body_next = rep_exit;
        if (need_body_close &&
            !emit_tag_close(body_rank, 0, rep_exit, body_next))
          return false;
        if (!tasks.push({body_id, body_next, {sp_s, false}}, MAX_NFA_STATES))
          return false;
        break;
      }

      // Build optional / unbounded tail first (after mandatory iterations).
      uint32_t tail_entry = rep_exit;
      if (max_rep == REPEAT_INF) {
        // Single-copy star/plus loop (zero static duplication of body).
        NfaState join_st{};
        join_st.op = NfaOp::Jump;
        uint32_t body_join = INVALID_STATE;
        if (!nfa.add_state(join_st, body_join))
          return false;

        uint32_t loop_entry = body_join;
        uint32_t loop_back_target = body_join;
        uint32_t body_exit = INVALID_STATE;

        if (body.can_match_empty()) {
          NfaState enter_next{};
          enter_next.op = NfaOp::IterEnter;
          enter_next.rank = rank;
          enter_next.aux = 0; // subsequent iteration: empty forbidden
          enter_next.out1 = body_join;
          if (!nfa.add_state(enter_next, loop_back_target))
            return false;

          if (min_rep <= 1) {
            NfaState enter_first{};
            enter_first.op = NfaOp::IterEnter;
            enter_first.rank = rank;
            enter_first.aux = 1; // first iteration: empty exits once, no loop
            enter_first.out1 = body_join;
            if (!nfa.add_state(enter_first, loop_entry))
              return false;
          } else {
            loop_entry = loop_back_target;
          }

          NfaState exit_chk{};
          exit_chk.op = NfaOp::IterExit;
          exit_chk.rank = rank;
          exit_chk.out1 = loop_back_target;
          exit_chk.out2 = rep_exit;
          if (!nfa.add_state(exit_chk, body_exit))
            return false;
        } else {
          NfaState loop_sp{};
          loop_sp.op = NfaOp::Split;
          loop_sp.rank = INVALID_RANK;
          loop_sp.out1 = body_join;
          loop_sp.out2 = rep_exit;
          if (!nfa.add_state(loop_sp, body_exit))
            return false;
        }

        uint32_t body_next = body_exit;
        if (need_body_close &&
            !emit_tag_close(body_rank, 0, body_exit, body_next))
          return false;
        if (!tasks.push({body_id, body_next, {body_join, false}},
                        MAX_NFA_STATES))
          return false;

        if (min_rep == 0) {
          NfaState sp_st{};
          sp_st.op = NfaOp::Split;
          sp_st.rank = INVALID_RANK;
          sp_st.out1 = loop_entry;
          uint32_t bypass = INVALID_STATE;
          if (!emit_reset(body.group_first, body.group_last, rep_exit, bypass))
            return false;
          sp_st.out2 = bypass;
          if (!nfa.add_state(sp_st, tail_entry))
            return false;
        } else if (min_rep == 1) {
          tail_entry = loop_entry;
        } else {
          // min_rep >= 2: tail after min mandatory copies is optional.
          NfaState opt_sp{};
          opt_sp.op = NfaOp::Split;
          opt_sp.rank = INVALID_RANK;
          opt_sp.out1 = loop_entry;
          opt_sp.out2 = rep_exit;
          if (!nfa.add_state(opt_sp, tail_entry))
            return false;
        }
      } else if (max_rep > min_rep) {
        // Finite optional copies k = max_rep down to min_rep + 1.
        uint32_t next_opt = INVALID_STATE;
        for (uint16_t k = max_rep; k > min_rep; --k) {
          const bool is_first = (min_rep == 0 && k == 1);
          uint32_t iter_entry = INVALID_STATE;
          if (body.can_match_empty()) {
            NfaState exit_chk{};
            exit_chk.op = NfaOp::IterExit;
            exit_chk.rank = rank;
            exit_chk.out1 = next_opt;
            exit_chk.out2 = rep_exit;
            uint32_t exit_s = INVALID_STATE;
            if (!nfa.add_state(exit_chk, exit_s))
              return false;

            uint32_t body_next = exit_s;
            if (need_body_close &&
                !emit_tag_close(body_rank, 0, exit_s, body_next))
              return false;

            NfaState enter_st{};
            enter_st.op = NfaOp::IterEnter;
            enter_st.rank = rank;
            enter_st.aux = is_first ? 1 : 0;
            if (!nfa.add_state(enter_st, iter_entry))
              return false;
            if (!tasks.push({body_id, body_next, {iter_entry, false}},
                            MAX_NFA_STATES))
              return false;
          } else {
            uint32_t after_iter = rep_exit;
            if (next_opt != INVALID_STATE) {
              NfaState sp_next{};
              sp_next.op = NfaOp::Split;
              sp_next.rank = INVALID_RANK;
              sp_next.out1 = next_opt;
              sp_next.out2 = rep_exit;
              if (!nfa.add_state(sp_next, after_iter))
                return false;
            }
            uint32_t body_next = after_iter;
            if (need_body_close &&
                !emit_tag_close(body_rank, 0, after_iter, body_next))
              return false;
            NfaState join_st{};
            join_st.op = NfaOp::Jump;
            if (!nfa.add_state(join_st, iter_entry))
              return false;
            if (!tasks.push({body_id, body_next, {iter_entry, false}},
                            MAX_NFA_STATES))
              return false;
          }
          next_opt = iter_entry;
        }

        NfaState opt_sp{};
        opt_sp.op = NfaOp::Split;
        opt_sp.rank = INVALID_RANK;
        opt_sp.out1 = next_opt;
        if (min_rep == 0) {
          uint32_t bypass = INVALID_STATE;
          if (!emit_reset(body.group_first, body.group_last, rep_exit, bypass))
            return false;
          opt_sp.out2 = bypass;
        } else {
          opt_sp.out2 = rep_exit;
        }
        if (!nfa.add_state(opt_sp, tail_entry))
          return false;
      }

      // Prepend mandatory copies: for min_rep == 1 with REPEAT_INF, the single
      // loop already enforces the first mandatory iteration.
      const uint16_t mandatory_count =
          (max_rep == REPEAT_INF && min_rep == 1) ? 0 : min_rep;
      uint32_t cur_next = tail_entry;
      for (uint16_t k = mandatory_count; k > 0; --k) {
        uint32_t body_next = cur_next;
        if (need_body_close &&
            !emit_tag_close(body_rank, 0, cur_next, body_next))
          return false;
        if (k == 1) {
          if (!tasks.push({body_id, body_next, task.entry_patch},
                          MAX_NFA_STATES))
            return false;
          cur_next = INVALID_STATE;
        } else {
          NfaState join_st{};
          join_st.op = NfaOp::Jump;
          uint32_t join_s = INVALID_STATE;
          if (!nfa.add_state(join_st, join_s))
            return false;
          if (!tasks.push({body_id, body_next, {join_s, false}},
                          MAX_NFA_STATES))
            return false;
          cur_next = join_s;
        }
      }
      if (mandatory_count == 0)
        task.entry_patch.apply(nfa, tail_entry);
      break;
    }
    }
  }
  return nfa.start != INVALID_STATE;
}

// Compares two Okui-Suzuki histories h1 and h2 that converged at the same NFA
// state and byte offset.  Returns < 0 if h1 has higher POSIX priority, > 0 if
// h2 has higher priority, or 0 if identical.
int compare_histories(int32_t h1, int32_t h2, const BoundedVec<HNode> &arena,
                      BoundedVec<HNode> &seq1, BoundedVec<HNode> &seq2) {
  if (h1 == h2)
    return 0;

  // Parent indices are strictly decreasing (parent < idx), so walking the
  // larger index up finds the exact LCA in O(dist1 + dist2) with zero depth
  // metadata.
  int32_t a = h1;
  int32_t b = h2;
  while (a != b) {
    if (a > b)
      a = arena[static_cast<size_t>(a)].parent;
    else
      b = arena[static_cast<size_t>(b)].parent;
  }
  const int32_t lca = a;

  seq1.clear();
  for (int32_t cur = h1; cur != lca;
       cur = arena[static_cast<size_t>(cur)].parent) {
    const HNode &n = arena[static_cast<size_t>(cur)];
    if (n.kind != HEventKind::IterFirst && n.kind != HEventKind::IterNext) {
      if (!seq1.push(n, MAX_HNODES))
        return 0;
    }
  }
  seq2.clear();
  for (int32_t cur = h2; cur != lca;
       cur = arena[static_cast<size_t>(cur)].parent) {
    const HNode &n = arena[static_cast<size_t>(cur)];
    if (n.kind != HEventKind::IterFirst && n.kind != HEventKind::IterNext) {
      if (!seq2.push(n, MAX_HNODES))
        return 0;
    }
  }

  // Reverse into forward chronological order (oldest event after LCA first).
  for (size_t i = 0; i < seq1.len / 2; ++i)
    cpp::swap(seq1[i], seq1[seq1.len - 1 - i]);
  for (size_t i = 0; i < seq2.len / 2; ++i)
    cpp::swap(seq2[i], seq2[seq2.len - 1 - i]);

  // First pass: compare subexpression Open/Close events at the smallest
  // differing pre-order AST rank (parent < left child < right child).
  uint16_t best_rank = INVALID_RANK;
  int best_cmp = 0;

  auto check_rank = [&](uint16_t r) {
    if (r >= best_rank)
      return;
    size_t i1 = 0;
    size_t i2 = 0;
    while (true) {
      while (i1 < seq1.len &&
             (seq1[i1].rank != r || (seq1[i1].kind != HEventKind::Open &&
                                     seq1[i1].kind != HEventKind::Close)))
        ++i1;
      while (i2 < seq2.len &&
             (seq2[i2].rank != r || (seq2[i2].kind != HEventKind::Open &&
                                     seq2[i2].kind != HEventKind::Close)))
        ++i2;
      const bool has1 = i1 < seq1.len;
      const bool has2 = i2 < seq2.len;
      if (!has1 && !has2)
        return;
      if (has1 && has2) {
        const HNode &e1 = seq1[i1];
        const HNode &e2 = seq2[i2];
        if (e1.kind == e2.kind && e1.pos == e2.pos) {
          ++i1;
          ++i2;
          continue;
        }
        best_rank = r;
        if (e1.kind == HEventKind::Close && e2.kind == HEventKind::Close) {
          best_cmp = (e1.pos > e2.pos) ? -1 : 1;
        } else if (e1.kind == HEventKind::Open && e2.kind == HEventKind::Open) {
          best_cmp = (e1.pos < e2.pos) ? -1 : 1;
        } else {
          // One side closed an already-open subexpression while the other
          // opened it: still-open wins over early close.
          best_cmp = (e1.kind == HEventKind::Close) ? 1 : -1;
        }
        return;
      }
      // Exactly one side has a remaining event at rank r:
      // - Close: that side closed an already-open subexpression early while
      //   the other side is still inside it (longer), so the other side wins.
      // - Open: that side entered/matched the subexpression while the other
      //   bypassed it, so matching beats bypassing.
      const HNode &e = has1 ? seq1[i1] : seq2[i2];
      best_rank = r;
      if (e.kind == HEventKind::Close)
        best_cmp = has1 ? 1 : -1;
      else
        best_cmp = has1 ? -1 : 1;
      return;
    }
  };

  for (size_t i = 0; i < seq1.len; ++i) {
    if (seq1[i].kind == HEventKind::Open || seq1[i].kind == HEventKind::Close)
      check_rank(seq1[i].rank);
  }
  for (size_t i = 0; i < seq2.len; ++i) {
    if (seq2[i].kind == HEventKind::Open || seq2[i].kind == HEventKind::Close)
      check_rank(seq2[i].rank);
  }
  if (best_cmp != 0)
    return best_cmp;

  // Tie-breaker when all subexpression spans are identical: prefer the left
  // branch of the outermost differing Alt.
  uint16_t best_alt_rank = INVALID_RANK;
  int best_alt_cmp = 0;
  auto check_alt = [&](uint16_t r) {
    if (r >= best_alt_rank)
      return;
    size_t i1 = 0;
    size_t i2 = 0;
    while (true) {
      while (i1 < seq1.len &&
             (seq1[i1].rank != r || (seq1[i1].kind != HEventKind::AltLeft &&
                                     seq1[i1].kind != HEventKind::AltRight)))
        ++i1;
      while (i2 < seq2.len &&
             (seq2[i2].rank != r || (seq2[i2].kind != HEventKind::AltLeft &&
                                     seq2[i2].kind != HEventKind::AltRight)))
        ++i2;
      const bool has1 = i1 < seq1.len;
      const bool has2 = i2 < seq2.len;
      if (!has1 && !has2)
        return;
      if (has1 && has2 && seq1[i1].kind == seq2[i2].kind) {
        ++i1;
        ++i2;
        continue;
      }
      best_alt_rank = r;
      if (has1 && has2)
        best_alt_cmp = (seq1[i1].kind == HEventKind::AltLeft) ? -1 : 1;
      else
        best_alt_cmp = has1 ? -1 : 1;
      return;
    }
  };
  for (size_t i = 0; i < seq1.len; ++i) {
    if (seq1[i].kind == HEventKind::AltLeft ||
        seq1[i].kind == HEventKind::AltRight)
      check_alt(seq1[i].rank);
  }
  for (size_t i = 0; i < seq2.len; ++i) {
    if (seq2[i].kind == HEventKind::AltLeft ||
        seq2[i].kind == HEventKind::AltRight)
      check_alt(seq2[i].rank);
  }
  return best_alt_cmp;
}

// Checks whether the current iteration of Repeat(rank) began at byte offset
// pos (0 bytes consumed).  Returns:
//   0 -> non-empty iteration (began at an earlier byte < pos)
//   1 -> empty first iteration (may exit once, must not loop)
//   2 -> empty subsequent iteration (must be rejected)
int check_empty_iter(int32_t hist, uint16_t rank, uint32_t pos,
                     const BoundedVec<HNode> &arena) {
  for (int32_t cur = hist; cur != -1;) {
    const HNode &n = arena[static_cast<size_t>(cur)];
    if (n.pos < pos)
      return 0;
    if (n.rank == rank) {
      if (n.kind == HEventKind::IterFirst)
        return 1;
      if (n.kind == HEventKind::IterNext)
        return 2;
    }
    cur = n.parent;
  }
  return 0;
}

struct Thread {
  uint32_t state;
  int32_t hist;
  uint32_t tag_slot;
};

// Double-buffered flat tag matrix + thread list bounded by MAX_SUBMATCH_BYTES.
struct ThreadList {
  BoundedVec<Thread> threads;
  cpp::unique_ptr<int32_t[]> tags;
  size_t tag_stride = 0; // 2 * num_groups
  size_t tag_slot_cap = 0;
  size_t tag_slot_used = 0;
  size_t max_slots = 0;

  ThreadList() = default;
  ThreadList(ThreadList &&) = delete;
  ThreadList &operator=(ThreadList &&) = delete;

  bool init(size_t num_groups, size_t max_bytes) {
    if (mul_overflow(num_groups, size_t(2), tag_stride) || tag_stride == 0)
      return false;
    size_t bytes_per_slot = 0;
    if (mul_overflow(tag_stride, sizeof(int32_t), bytes_per_slot) ||
        bytes_per_slot == 0)
      return false;
    max_slots = max_bytes / bytes_per_slot;
    return max_slots > 0;
  }

  void clear() {
    threads.clear();
    tag_slot_used = 0;
  }

  bool alloc_slot(uint32_t &out_slot) {
    if (tag_slot_used == tag_slot_cap) {
      if (tag_slot_used >= max_slots)
        return false;
      size_t new_cap = tag_slot_cap == 0 ? 16 : tag_slot_cap;
      if (tag_slot_cap > 0) {
        if (mul_overflow(new_cap, size_t(2), new_cap) || new_cap > max_slots)
          new_cap = max_slots;
      } else if (new_cap > max_slots) {
        new_cap = max_slots;
      }
      size_t total_ints = 0;
      if (mul_overflow(new_cap, tag_stride, total_ints))
        return false;
      auto buf = make_unique_for_overwrite<int32_t[]>(total_ints);
      if (!buf)
        return false;
      const size_t copy_ints = tag_slot_used * tag_stride;
      for (size_t i = 0; i < copy_ints; ++i)
        buf[i] = tags[i];
      tags = buf.take_unique();
      tag_slot_cap = new_cap;
    }
    out_slot = static_cast<uint32_t>(tag_slot_used);
    ++tag_slot_used;
    return true;
  }

  int32_t *slot_ptr(uint32_t slot) {
    return tags.get() + static_cast<size_t>(slot) * tag_stride;
  }
  const int32_t *slot_ptr(uint32_t slot) const {
    return tags.get() + static_cast<size_t>(slot) * tag_stride;
  }
};

// Compacts the HNode arena between byte steps, retaining only nodes reachable
// from active threads down to their global LCA.
bool compact_history_arena(BoundedVec<HNode> &arena, ThreadList &active) {
  if (active.threads.len <= 1) {
    arena.clear();
    if (active.threads.len == 1)
      active.threads[0].hist = -1;
    return true;
  }

  // Compute global LCA across all active threads.
  int32_t lca = active.threads[0].hist;
  for (size_t i = 1; i < active.threads.len && lca != -1; ++i) {
    int32_t a = lca;
    int32_t b = active.threads[i].hist;
    while (a != b) {
      if (a > b)
        a = arena[static_cast<size_t>(a)].parent;
      else
        b = arena[static_cast<size_t>(b)].parent;
    }
    lca = a;
  }

  // Mark live nodes strictly above lca.
  const size_t n = arena.len;
  auto remap = make_unique_for_overwrite<int32_t[]>(n);
  if (!remap)
    return false;
  for (size_t i = 0; i < n; ++i)
    remap[i] = -1;

  for (size_t i = 0; i < active.threads.len; ++i) {
    for (int32_t cur = active.threads[i].hist; cur > lca && cur != -1;) {
      if (remap[static_cast<size_t>(cur)] == 1)
        break;
      remap[static_cast<size_t>(cur)] = 1;
      cur = arena[static_cast<size_t>(cur)].parent;
    }
  }

  size_t write_idx = 0;
  for (size_t i = 0; i < n; ++i) {
    if (remap[i] != 1)
      continue;
    HNode node = arena[i];
    node.parent =
        (node.parent > lca && node.parent != -1) ? remap[node.parent] : -1;
    remap[i] = static_cast<int32_t>(write_idx);
    arena[write_idx] = node;
    ++write_idx;
  }
  arena.len = write_idx;
  for (size_t i = 0; i < active.threads.len; ++i) {
    const int32_t h = active.threads[i].hist;
    active.threads[i].hist = (h > lca && h != -1) ? remap[h] : -1;
  }
  return true;
}

struct EpsWorkItem {
  uint32_t state;
  int32_t hist;
  uint32_t tag_slot;
};

MatchResult run_submatch_nfa(const SubmatchNFA &nfa, const ExprPool &pool,
                             size_t num_groups, cpp::string_view input,
                             MatchSpan span, regoff_t base_offset, int cflags,
                             int eflags, cpp::span<regmatch_t> pmatch) {
  const size_t span_len = span.end - span.start;
  if (span_len >= static_cast<size_t>(cpp::numeric_limits<int32_t>::max()))
    return MatchResult::OutOfMemory;

  const size_t tracked_groups = cpp::min(pmatch.size() - 1, num_groups);
  const size_t nstates = nfa.states.len;
  // Budget working memory across curr, next, and epsilon scratch tag pools
  // within MAX_SUBMATCH_BYTES (256 KiB).
  const size_t per_list_budget = MAX_SUBMATCH_BYTES / 3;
  ThreadList curr;
  ThreadList next;
  ThreadList eps_pool;
  if (!curr.init(tracked_groups, per_list_budget) ||
      !next.init(tracked_groups, per_list_budget) ||
      !eps_pool.init(tracked_groups, per_list_budget))
    return MatchResult::OutOfMemory;

  BoundedVec<HNode> h_arena;
  BoundedVec<HNode> cmp_seq1;
  BoundedVec<HNode> cmp_seq2;
  BoundedVec<EpsWorkItem> eps_work;

  auto state_slot = make_unique_for_overwrite<int32_t[]>(nstates);
  auto eps_seen_gen = make_unique_for_overwrite<uint32_t[]>(nstates);
  auto eps_best_hist = make_unique_for_overwrite<int32_t[]>(nstates);
  if (!state_slot || !eps_seen_gen || !eps_best_hist)
    return MatchResult::OutOfMemory;
  for (size_t i = 0; i < nstates; ++i) {
    state_slot[i] = -1;
    eps_seen_gen[i] = 0;
    eps_best_hist[i] = -1;
  }

  auto push_hnode = [&](int32_t parent, uint32_t pos, uint16_t rank,
                        HEventKind kind, int32_t &out_h) -> bool {
    if (h_arena.len >= MAX_HNODES)
      return false;
    out_h = static_cast<int32_t>(h_arena.len);
    return h_arena.push({parent, pos, rank, kind, 0}, MAX_HNODES);
  };

  auto copy_tags = [&](int32_t *dst, const int32_t *src) {
    for (size_t i = 0; i < curr.tag_stride; ++i)
      dst[i] = src[i];
  };

  // Seed initial thread at nfa.start with all group tags unset (-1).
  uint32_t init_slot = 0;
  if (!eps_pool.alloc_slot(init_slot))
    return MatchResult::OutOfMemory;
  int32_t *init_tags = eps_pool.slot_ptr(init_slot);
  for (size_t i = 0; i < eps_pool.tag_stride; ++i)
    init_tags[i] = UNSET_TAG;

  uint32_t eps_gen = 0;
  int32_t best_match_hist = -1;
  bool found_match = false;
  auto best_match_tags = make_unique_for_overwrite<int32_t[]>(curr.tag_stride);
  if (!best_match_tags)
    return MatchResult::OutOfMemory;

  // Expands epsilon transitions from eps_work at byte offset pos into dst.
  auto expand_epsilon = [&](uint32_t pos, ThreadList &dst) -> MatchResult {
    ++eps_gen;
    if (eps_gen == 0) {
      for (size_t i = 0; i < nstates; ++i)
        eps_seen_gen[i] = 0;
      eps_gen = 1;
    }
    const uint8_t ctx = anchor_ctx_at(input, span.start + pos, cflags, eflags);

    auto enqueue_eps = [&](uint32_t st, int32_t hist, uint32_t slot) -> bool {
      if (st == INVALID_STATE)
        return true;
      const NfaOp op = nfa.states[st].op;
      // Deduplicate intermediate epsilon states (except IterExit, where
      // start_pos == pos checks depend on the thread's IterEnter history).
      if (op != NfaOp::Literal && op != NfaOp::ByteSet && op != NfaOp::Match &&
          op != NfaOp::IterExit) {
        if (eps_seen_gen[st] == eps_gen) {
          if (compare_histories(hist, eps_best_hist[st], h_arena, cmp_seq1,
                                cmp_seq2) >= 0)
            return true;
        }
        eps_seen_gen[st] = eps_gen;
        eps_best_hist[st] = hist;
      }
      return eps_work.push({st, hist, slot}, MAX_NFA_STATES * 4);
    };

    while (!eps_work.empty()) {
      EpsWorkItem item = eps_work.pop();
      const NfaState &st = nfa.states[item.state];
      switch (st.op) {
      case NfaOp::Dead:
        break;
      case NfaOp::Match:
        if (pos == span_len) {
          if (!found_match || compare_histories(item.hist, best_match_hist,
                                                h_arena, cmp_seq1,
                                                cmp_seq2) < 0) {
            found_match = true;
            best_match_hist = item.hist;
            copy_tags(best_match_tags.get(), eps_pool.slot_ptr(item.tag_slot));
          }
        }
        break;
      case NfaOp::Literal:
      case NfaOp::ByteSet: {
        if (pos == span_len)
          break;
        const int32_t existing = state_slot[item.state];
        if (existing < 0) {
          uint32_t dst_slot = 0;
          if (!dst.alloc_slot(dst_slot))
            return MatchResult::OutOfMemory;
          copy_tags(dst.slot_ptr(dst_slot), eps_pool.slot_ptr(item.tag_slot));
          const int32_t tidx = static_cast<int32_t>(dst.threads.len);
          if (!dst.threads.push({item.state, item.hist, dst_slot}, nstates))
            return MatchResult::OutOfMemory;
          state_slot[item.state] = tidx;
        } else {
          Thread &cur_t = dst.threads[static_cast<size_t>(existing)];
          if (compare_histories(item.hist, cur_t.hist, h_arena, cmp_seq1,
                                cmp_seq2) < 0) {
            cur_t.hist = item.hist;
            copy_tags(dst.slot_ptr(cur_t.tag_slot),
                      eps_pool.slot_ptr(item.tag_slot));
          }
        }
        break;
      }
      case NfaOp::Anchor:
        if ((ctx & st.aux) == st.aux) {
          if (!enqueue_eps(st.out1, item.hist, item.tag_slot))
            return MatchResult::OutOfMemory;
        }
        break;
      case NfaOp::Jump:
        if (!enqueue_eps(st.out1, item.hist, item.tag_slot))
          return MatchResult::OutOfMemory;
        break;
      case NfaOp::Split: {
        int32_t h1 = item.hist;
        int32_t h2 = item.hist;
        if (st.rank != INVALID_RANK) {
          if (!push_hnode(item.hist, pos, st.rank, HEventKind::AltLeft, h1) ||
              !push_hnode(item.hist, pos, st.rank, HEventKind::AltRight, h2))
            return MatchResult::OutOfMemory;
        }
        // Push out2 first so LIFO explores higher-priority out1 first.
        if (!enqueue_eps(st.out2, h2, item.tag_slot) ||
            !enqueue_eps(st.out1, h1, item.tag_slot))
          return MatchResult::OutOfMemory;
        break;
      }
      case NfaOp::TagOpen: {
        int32_t nh = item.hist;
        if (!push_hnode(item.hist, pos, st.rank, HEventKind::Open, nh))
          return MatchResult::OutOfMemory;
        const uint16_t gid = static_cast<uint16_t>(st.val & 0xFFFFu);
        const uint16_t g_last = static_cast<uint16_t>((st.val >> 16) & 0xFFFFu);
        uint32_t new_slot = item.tag_slot;
        if (gid > 0 && gid <= tracked_groups) {
          if (!eps_pool.alloc_slot(new_slot))
            return MatchResult::OutOfMemory;
          int32_t *t = eps_pool.slot_ptr(new_slot);
          copy_tags(t, eps_pool.slot_ptr(item.tag_slot));
          t[(gid - 1) * 2] = static_cast<int32_t>(pos);
          t[(gid - 1) * 2 + 1] = UNSET_TAG;
          // Reset all strictly enclosed inner groups on outer group entry.
          const uint16_t reset_end =
              cpp::min(g_last, static_cast<uint16_t>(tracked_groups));
          for (uint16_t g = static_cast<uint16_t>(gid + 1); g <= reset_end;
               ++g) {
            t[(g - 1) * 2] = UNSET_TAG;
            t[(g - 1) * 2 + 1] = UNSET_TAG;
          }
        }
        if (!enqueue_eps(st.out1, nh, new_slot))
          return MatchResult::OutOfMemory;
        break;
      }
      case NfaOp::TagClose: {
        int32_t nh = item.hist;
        if (!push_hnode(item.hist, pos, st.rank, HEventKind::Close, nh))
          return MatchResult::OutOfMemory;
        const uint16_t gid = static_cast<uint16_t>(st.val & 0xFFFFu);
        uint32_t new_slot = item.tag_slot;
        if (gid > 0 && gid <= tracked_groups) {
          if (!eps_pool.alloc_slot(new_slot))
            return MatchResult::OutOfMemory;
          int32_t *t = eps_pool.slot_ptr(new_slot);
          copy_tags(t, eps_pool.slot_ptr(item.tag_slot));
          t[(gid - 1) * 2 + 1] = static_cast<int32_t>(pos);
        }
        if (!enqueue_eps(st.out1, nh, new_slot))
          return MatchResult::OutOfMemory;
        break;
      }
      case NfaOp::ResetGroups: {
        const uint16_t g_first = static_cast<uint16_t>(st.val & 0xFFFFu);
        const uint16_t g_last = static_cast<uint16_t>((st.val >> 16) & 0xFFFFu);
        uint32_t new_slot = item.tag_slot;
        if (g_first > 0 && g_first <= tracked_groups) {
          if (!eps_pool.alloc_slot(new_slot))
            return MatchResult::OutOfMemory;
          int32_t *t = eps_pool.slot_ptr(new_slot);
          copy_tags(t, eps_pool.slot_ptr(item.tag_slot));
          const uint16_t reset_end =
              cpp::min(g_last, static_cast<uint16_t>(tracked_groups));
          for (uint16_t g = g_first; g <= reset_end; ++g) {
            t[(g - 1) * 2] = UNSET_TAG;
            t[(g - 1) * 2 + 1] = UNSET_TAG;
          }
        }
        if (!enqueue_eps(st.out1, item.hist, new_slot))
          return MatchResult::OutOfMemory;
        break;
      }
      case NfaOp::IterEnter: {
        int32_t nh = item.hist;
        const HEventKind ek =
            st.aux != 0 ? HEventKind::IterFirst : HEventKind::IterNext;
        if (!push_hnode(item.hist, pos, st.rank, ek, nh))
          return MatchResult::OutOfMemory;
        if (!enqueue_eps(st.out1, nh, item.tag_slot))
          return MatchResult::OutOfMemory;
        break;
      }
      case NfaOp::IterExit: {
        const int empty_kind = check_empty_iter(item.hist, st.rank, pos, h_arena);
        if (empty_kind == 2)
          break; // Forbidden empty subsequent iteration.
        if (empty_kind == 1) {
          // Empty first iteration may exit once, never loop.
          if (!enqueue_eps(st.out2, item.hist, item.tag_slot))
            return MatchResult::OutOfMemory;
        } else {
          // Non-empty iteration may exit or continue looping.
          if (!enqueue_eps(st.out2, item.hist, item.tag_slot) ||
              !enqueue_eps(st.out1, item.hist, item.tag_slot))
            return MatchResult::OutOfMemory;
        }
        break;
      }
      }
    }

    // Clear touched state_slot entries for the next byte step.
    for (size_t i = 0; i < dst.threads.len; ++i)
      state_slot[dst.threads[i].state] = -1;
    return MatchResult::Match;
  };

  if (!eps_work.push({nfa.start, -1, init_slot}, MAX_NFA_STATES * 4))
    return MatchResult::OutOfMemory;
  MatchResult r = expand_epsilon(0, curr);
  if (r != MatchResult::Match)
    return r;

  // Step through each byte of the already-isolated match slice [span.start,
  // span.end).
  for (size_t i = 0; i < span_len; ++i) {
    const uint8_t c = static_cast<uint8_t>(input[span.start + i]);
    const uint32_t next_pos = static_cast<uint32_t>(i + 1);
    next.clear();
    eps_pool.clear();
    eps_work.clear();

    for (size_t t = 0; t < curr.threads.len; ++t) {
      const Thread &th = curr.threads[t];
      const NfaState &st = nfa.states[th.state];
      bool matched = false;
      if (st.op == NfaOp::Literal)
        matched = (c == static_cast<uint8_t>(st.val) || c == st.aux);
      else if (st.op == NfaOp::ByteSet)
        matched = pool.get_byte_set(st.val).test(c);
      if (!matched)
        continue;
      uint32_t eslot = 0;
      if (!eps_pool.alloc_slot(eslot))
        return MatchResult::OutOfMemory;
      copy_tags(eps_pool.slot_ptr(eslot), curr.slot_ptr(th.tag_slot));
      if (!eps_work.push({st.out1, th.hist, eslot}, MAX_NFA_STATES * 4))
        return MatchResult::OutOfMemory;
    }

    r = expand_epsilon(next_pos, next);
    if (r != MatchResult::Match)
      return r;

    cpp::swap(curr.threads.data, next.threads.data);
    cpp::swap(curr.threads.len, next.threads.len);
    cpp::swap(curr.threads.cap, next.threads.cap);
    cpp::swap(curr.tags, next.tags);
    cpp::swap(curr.tag_slot_cap, next.tag_slot_cap);
    cpp::swap(curr.tag_slot_used, next.tag_slot_used);

    // Compact or reset history arena between bytes so long deterministic
    // matches use O(1) history memory.
    if (curr.threads.len <= 1 || h_arena.len > MAX_HNODES / 2) {
      if (!compact_history_arena(h_arena, curr))
        return MatchResult::OutOfMemory;
    }
  }

  if (!found_match)
    return MatchResult::NoMatch;

  for (size_t g = 1; g <= tracked_groups; ++g) {
    const int32_t so = best_match_tags[(g - 1) * 2];
    const int32_t eo = best_match_tags[(g - 1) * 2 + 1];
    if (so >= 0 && eo >= so) {
      pmatch[g].rm_so = base_offset + static_cast<regoff_t>(span.start) + so;
      pmatch[g].rm_eo = base_offset + static_cast<regoff_t>(span.start) + eo;
    } else {
      pmatch[g].rm_so = -1;
      pmatch[g].rm_eo = -1;
    }
  }
  return MatchResult::Match;
}

} // namespace

ErrorOr<SubmatchId> SubmatchTree::add_node(SubmatchNode node) {
  if (node_count >= MAX_NODES)
    return Error(REG_ESPACE);
  if (node_count == node_capacity) {
    size_t new_cap = node_capacity == 0 ? 16 : node_capacity;
    if (node_capacity > 0) {
      if (mul_overflow(new_cap, size_t(2), new_cap) || new_cap > MAX_NODES)
        new_cap = MAX_NODES;
    }
    auto new_nodes = make_unique_for_overwrite<SubmatchNode[]>(new_cap);
    if (!new_nodes)
      return Error(REG_ESPACE);
    for (size_t i = 0; i < node_count; ++i)
      new_nodes[i] = nodes[i];
    nodes = new_nodes.take_unique();
    node_capacity = new_cap;
  }
  const SubmatchId id = static_cast<SubmatchId>(node_count);
  nodes[id] = node;
  ++node_count;
  return id;
}

ErrorOr<SubmatchId> SubmatchTree::make_empty_str() {
  SubmatchNode n{};
  n.kind = SubmatchKind::EmptyStr;
  n.flags = SubmatchNode::FLAG_CAN_MATCH_EMPTY;
  n.fixed_len = 0;
  return add_node(n);
}

ErrorOr<SubmatchId> SubmatchTree::make_leaf_from_expr(ExprId id,
                                                      const ExprPool &pool) {
  const Expr e = pool.get(id);
  SubmatchNode n{};
  switch (e.kind) {
  case ExprKind::EmptySet:
    n.kind = SubmatchKind::EmptySet;
    n.fixed_len = VARIABLE_LEN;
    break;
  case ExprKind::EmptyStr:
    n.kind = SubmatchKind::EmptyStr;
    n.flags = SubmatchNode::FLAG_CAN_MATCH_EMPTY;
    n.fixed_len = 0;
    break;
  case ExprKind::Literal:
    n.kind = SubmatchKind::Literal;
    n.fixed_len = 1;
    n.a = static_cast<uint32_t>(e.lit.lo) |
          (static_cast<uint32_t>(e.lit.hi) << 8);
    break;
  case ExprKind::ByteSet:
    n.kind = SubmatchKind::ByteSet;
    n.fixed_len = 1;
    n.a = e.byte_set_id;
    break;
  case ExprKind::Anchor:
    n.kind = SubmatchKind::Anchor;
    n.flags = SubmatchNode::FLAG_CAN_MATCH_EMPTY;
    n.fixed_len = 0;
    n.a = e.anchor_mask;
    break;
  case ExprKind::Concat:
  case ExprKind::Alt:
  case ExprKind::Star:
  case ExprKind::Repeat:
    LIBC_ASSERT(false);
    return Error(REG_BADPAT);
  }
  return add_node(n);
}

ErrorOr<SubmatchId> SubmatchTree::make_concat(SubmatchId left,
                                              SubmatchId right) {
  const SubmatchNode l = get(left);
  const SubmatchNode r = get(right);
  if (l.kind == SubmatchKind::EmptyStr)
    return right;
  if (r.kind == SubmatchKind::EmptyStr)
    return left;
  SubmatchNode n{};
  n.kind = SubmatchKind::Concat;
  n.flags = (l.can_match_empty() && r.can_match_empty())
                ? SubmatchNode::FLAG_CAN_MATCH_EMPTY
                : 0;
  n.fixed_len = saturate_fixed_add(l.fixed_len, r.fixed_len);
  merge_group_ranges(l, r, n.group_first, n.group_last);
  n.a = left;
  n.b = right;
  return add_node(n);
}

ErrorOr<SubmatchId> SubmatchTree::make_alt(SubmatchId left, SubmatchId right) {
  const SubmatchNode l = get(left);
  const SubmatchNode r = get(right);
  SubmatchNode n{};
  n.kind = SubmatchKind::Alt;
  n.flags = (l.can_match_empty() || r.can_match_empty())
                ? SubmatchNode::FLAG_CAN_MATCH_EMPTY
                : 0;
  if (l.fixed_len != VARIABLE_LEN && l.fixed_len == r.fixed_len &&
      !l.has_groups() && !r.has_groups())
    n.fixed_len = l.fixed_len;
  else
    n.fixed_len = VARIABLE_LEN;
  merge_group_ranges(l, r, n.group_first, n.group_last);
  n.a = left;
  n.b = right;
  return add_node(n);
}

ErrorOr<SubmatchId> SubmatchTree::make_repeat(SubmatchId body, uint16_t min,
                                              uint16_t max) {
  const SubmatchNode b = get(body);
  if (min == 1 && max == 1)
    return body;
  if (max > 1 && b.has_groups())
    repeated_groups.set_range(b.group_first, b.group_last);
  SubmatchNode n{};
  n.kind = SubmatchKind::Repeat;
  n.flags = (min == 0 || b.can_match_empty())
                ? SubmatchNode::FLAG_CAN_MATCH_EMPTY
                : 0;
  n.fixed_len = (min == max && b.fixed_len != VARIABLE_LEN)
                    ? saturate_fixed_mul(min, b.fixed_len)
                    : VARIABLE_LEN;
  n.group_first = b.group_first;
  n.group_last = b.group_last;
  n.a = body;
  n.b = static_cast<uint32_t>(min) | (static_cast<uint32_t>(max) << 16);
  return add_node(n);
}

ErrorOr<SubmatchId> SubmatchTree::make_group(uint16_t group_id,
                                             SubmatchId body) {
  const SubmatchNode b = get(body);
  SubmatchNode n{};
  n.kind = SubmatchKind::Group;
  n.flags = b.flags;
  n.fixed_len = b.fixed_len;
  n.group_first = group_id;
  n.group_last = b.has_groups() ? b.group_last : group_id;
  n.a = body;
  n.b = group_id;
  return add_node(n);
}

MatchResult extract_submatches(const SubmatchTree &tree, const ExprPool &pool,
                               cpp::string_view input, MatchSpan span,
                               regoff_t base_offset, int cflags, int eflags,
                               cpp::span<regmatch_t> pmatch) {
  if (pmatch.size() <= 1 || tree.num_groups() == 0 ||
      tree.root() == INVALID_SUBMATCH_ID)
    return MatchResult::Match;

  // Fixed-offset fast path: O(groups) integer arithmetic, zero NFA simulation.
  if (tree.get(tree.root()).fixed_len != VARIABLE_LEN)
    return extract_fixed_submatches(tree, span, base_offset, pmatch);

  cpp::unique_ptr<uint16_t[]> ranks;
  if (!assign_preorder_ranks(tree, ranks))
    return MatchResult::OutOfMemory;

  SubmatchNFA nfa;
  if (!compile_submatch_nfa(tree, ranks.get(), nfa))
    return MatchResult::OutOfMemory;

  return run_submatch_nfa(nfa, pool, tree.num_groups(), input, span,
                          base_offset, cflags, eflags, pmatch);
}

} // namespace regex
} // namespace LIBC_NAMESPACE_DECL
