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
#include "src/__support/CPP/array.h"
#include "src/__support/CPP/bit.h"
#include "src/__support/CPP/limits.h"
#include "src/__support/CPP/new.h"
#include "src/__support/CPP/span.h"
#include "src/__support/CPP/string_view.h"
#include "src/__support/CPP/unique_ptr.h"
#include "src/__support/CPP/utility.h"
#include "src/__support/checked_ptr.h"
#include "src/__support/error_or.h"
#include "src/__support/libc_assert.h"
#include "src/__support/macros/attributes.h"
#include "src/__support/macros/config.h"
#include "src/__support/macros/optimization.h"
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

  LIBC_NOINLINE bool reserve(size_t need, size_t max_elems) {
    if (need <= cap)
      return true;
    if (need > max_elems)
      return false;
    size_t new_cap = cap == 0 ? cpp::min<size_t>(16, max_elems) : cap;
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
    if (len >= max_elems)
      return false;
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
  T &operator[](size_t i) {
    LIBC_ASSERT(i < len);
    return data[i];
  }
  const T &operator[](size_t i) const {
    LIBC_ASSERT(i < len);
    return data[i];
  }
};

// Fixed-length fast path: computes every group's offset iteratively in O(nodes)
// without constructing or simulating an NFA.
MatchResult extract_fixed_submatches(const SubmatchTree &tree, MatchSpan span,
                                     regoff_t base_offset,
                                     cpp::span<regmatch_t> pmatch) {
  const size_t tracked = cpp::min(pmatch.size() - 1, tree.num_groups());
  for (size_t g = 1; g <= tracked; ++g) {
    pmatch[g].rm_so = -1;
    pmatch[g].rm_eo = -1;
  }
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
    case SubmatchKind::BackRef:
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
    case SubmatchKind::BackRef:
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

  LIBC_NOINLINE bool add_state(const NfaState &st, uint32_t &out_id) {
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

// Computes the minimum matched byte length for every SubmatchNode bottom-up so
// finite repeat unrolling clamps by span_len / min_body_len rather than
// span_len.
LIBC_NOINLINE bool compute_min_lengths(const SubmatchTree &tree,
                                       cpp::unique_ptr<uint32_t[]> &out_lens) {
  const size_t n = tree.size();
  if (n == 0)
    return false;
  auto lens = make_unique_for_overwrite<uint32_t[]>(n);
  if (!lens)
    return false;
  constexpr uint32_t INF_LEN = UINT32_MAX;
  auto sat_add = [](uint32_t a, uint32_t b) -> uint32_t {
    if (a == INF_LEN || b == INF_LEN)
      return INF_LEN;
    return (a > INF_LEN - b) ? INF_LEN : (a + b);
  };
  auto sat_mul = [](uint32_t count, uint32_t len) -> uint32_t {
    if (count == 0 || len == 0)
      return 0;
    if (len == INF_LEN || count > INF_LEN / len)
      return INF_LEN;
    return count * len;
  };
  for (size_t id = 0; id < n; ++id) {
    const SubmatchNode &node = tree.get(static_cast<SubmatchId>(id));
    switch (node.kind) {
    case SubmatchKind::EmptySet:
      lens[id] = INF_LEN;
      break;
    case SubmatchKind::EmptyStr:
    case SubmatchKind::Anchor:
    case SubmatchKind::BackRef:
      lens[id] = 0;
      break;
    case SubmatchKind::Literal:
    case SubmatchKind::ByteSet:
      lens[id] = 1;
      break;
    case SubmatchKind::Group:
      lens[id] = lens[node.a];
      break;
    case SubmatchKind::Concat:
      lens[id] = sat_add(lens[node.a], lens[node.b]);
      break;
    case SubmatchKind::Alt:
      lens[id] = cpp::min(lens[node.a], lens[node.b]);
      break;
    case SubmatchKind::Repeat:
      lens[id] = sat_mul(node.rep_min(), lens[node.a]);
      break;
    }
  }
  out_lens = lens.take_unique();
  return true;
}

LIBC_NOINLINE bool emit_reset(SubmatchNFA &nfa, uint16_t g_first,
                              uint16_t g_last, uint32_t next,
                              uint32_t &out_id) {
  if (g_first == 0) {
    out_id = next;
    return true;
  }
  NfaState rst{};
  rst.op = NfaOp::ResetGroups;
  rst.out1 = next;
  rst.val =
      static_cast<uint32_t>(g_first) | (static_cast<uint32_t>(g_last) << 16);
  return nfa.add_state(rst, out_id);
}

LIBC_NOINLINE bool emit_tag_open(SubmatchNFA &nfa, uint16_t rank,
                                 uint16_t group_id, uint16_t reset_hi,
                                 uint32_t next, uint32_t &out_id) {
  NfaState to{};
  to.op = NfaOp::TagOpen;
  to.rank = rank;
  to.out1 = next;
  to.val =
      static_cast<uint32_t>(group_id) | (static_cast<uint32_t>(reset_hi) << 16);
  return nfa.add_state(to, out_id);
}

LIBC_NOINLINE bool emit_tag_close(SubmatchNFA &nfa, uint16_t rank,
                                  uint16_t group_id, uint32_t next,
                                  uint32_t &out_id) {
  NfaState tc{};
  tc.op = NfaOp::TagClose;
  tc.rank = rank;
  tc.out1 = next;
  tc.val = group_id;
  return nfa.add_state(tc, out_id);
}

LIBC_NOINLINE bool
compile_repeat_task(const SubmatchTree &tree, const uint16_t *ranks,
                    const uint32_t *min_lens, size_t span_len, SubmatchNFA &nfa,
                    BoundedVec<CompileTask> &tasks, const CompileTask &task,
                    const SubmatchNode &node, uint16_t rank) {
  const SubmatchId body_id = node.a;
  const SubmatchNode &body = tree.get(body_id);
  const uint16_t body_rank = ranks[body_id];
  const uint16_t min_rep = node.rep_min();
  uint16_t max_rep = node.rep_max();
  // A body with minimum matched byte length min_body_len > 0 can execute at
  // most span_len / min_body_len times on this matched slice.
  const uint32_t min_body_len = min_lens[body_id];
  if (min_body_len > 0 && max_rep != REPEAT_INF && max_rep > min_rep) {
    const size_t max_possible =
        (min_body_len == UINT32_MAX) ? size_t(0) : (span_len / min_body_len);
    const size_t clamped = cpp::min<size_t>(max_rep, max_possible);
    max_rep = cpp::max(min_rep, static_cast<uint16_t>(clamped));
  }
  const bool need_body_tags = body.kind != SubmatchKind::Group &&
                              body.kind != SubmatchKind::Repeat &&
                              body.fixed_len == VARIABLE_LEN;

  // Wrap the whole Repeat with paired TagOpen(rank)/TagClose(rank) so the
  // entire repetition maximises its total length before individual
  // iterations and never emits an unpaired Close event.
  uint32_t rep_open = INVALID_STATE;
  if (!emit_tag_open(nfa, rank, 0, 0, INVALID_STATE, rep_open))
    return false;
  task.entry_patch.apply(nfa, rep_open);
  const PatchSlot inner_patch{rep_open, false};

  uint32_t rep_exit = INVALID_STATE;
  if (!emit_tag_close(nfa, rank, 0, task.next_state, rep_exit))
    return false;

  // Helper to push a single copy of body with paired Open/Close tags when
  // body is variable-length and neither Group nor Repeat.
  auto push_body = [&](uint32_t next_s, PatchSlot patch) -> bool {
    uint32_t b_next = next_s;
    if (need_body_tags && !emit_tag_close(nfa, body_rank, 0, next_s, b_next))
      return false;
    PatchSlot b_patch = patch;
    if (need_body_tags) {
      uint32_t b_open = INVALID_STATE;
      if (!emit_tag_open(nfa, body_rank, 0, 0, INVALID_STATE, b_open))
        return false;
      patch.apply(nfa, b_open);
      b_patch = {b_open, false};
    }
    return tasks.push({body_id, b_next, b_patch}, MAX_NFA_STATES);
  };

  if (max_rep == 0) {
    uint32_t bypass = INVALID_STATE;
    if (!emit_reset(nfa, body.group_first, body.group_last, rep_exit, bypass))
      return false;
    inner_patch.apply(nfa, bypass);
    return true;
  }

  if (min_rep == 0 && max_rep == 1) {
    NfaState sp_st{};
    sp_st.op = NfaOp::Split;
    sp_st.rank = INVALID_RANK;
    uint32_t sp_s = INVALID_STATE;
    if (!nfa.add_state(sp_st, sp_s))
      return false;
    uint32_t bypass = INVALID_STATE;
    if (!emit_reset(nfa, body.group_first, body.group_last, rep_exit, bypass))
      return false;
    nfa.states[sp_s].out2 = bypass;
    inner_patch.apply(nfa, sp_s);
    return push_body(rep_exit, {sp_s, false});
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

    if (!push_body(body_exit, {body_join, false}))
      return false;

    if (min_rep == 0) {
      NfaState sp_st{};
      sp_st.op = NfaOp::Split;
      sp_st.rank = INVALID_RANK;
      sp_st.out1 = loop_entry;
      uint32_t bypass = INVALID_STATE;
      if (!emit_reset(nfa, body.group_first, body.group_last, rep_exit, bypass))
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

        NfaState enter_st{};
        enter_st.op = NfaOp::IterEnter;
        enter_st.rank = rank;
        enter_st.aux = is_first ? 1 : 0;
        if (!nfa.add_state(enter_st, iter_entry))
          return false;
        if (!push_body(exit_s, {iter_entry, false}))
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
        NfaState join_st{};
        join_st.op = NfaOp::Jump;
        if (!nfa.add_state(join_st, iter_entry))
          return false;
        if (!push_body(after_iter, {iter_entry, false}))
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
      if (!emit_reset(nfa, body.group_first, body.group_last, rep_exit, bypass))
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
    if (k == 1) {
      if (!push_body(cur_next, inner_patch))
        return false;
      cur_next = INVALID_STATE;
    } else {
      NfaState join_st{};
      join_st.op = NfaOp::Jump;
      uint32_t join_s = INVALID_STATE;
      if (!nfa.add_state(join_st, join_s))
        return false;
      if (!push_body(cur_next, {join_s, false}))
        return false;
      cur_next = join_s;
    }
  }
  if (mandatory_count == 0)
    inner_patch.apply(nfa, tail_entry);
  return true;
}

// Compiles SubmatchTree into a bounded Tagged NFA iteratively.
bool compile_submatch_nfa(const SubmatchTree &tree, const uint16_t *ranks,
                          size_t span_len, SubmatchNFA &nfa) {
  cpp::unique_ptr<uint32_t[]> min_lens;
  if (!compute_min_lengths(tree, min_lens))
    return false;
  NfaState match_st{};
  match_st.op = NfaOp::Match;
  if (!nfa.add_state(match_st, nfa.match))
    return false;

  BoundedVec<CompileTask> tasks;
  if (!tasks.push({tree.root(), nfa.match, {INVALID_STATE, false}},
                  MAX_NFA_STATES))
    return false;

  auto emit_tag_open = [&](uint16_t rank, uint16_t group_id, uint16_t reset_hi,
                           uint32_t next, uint32_t &out_id) -> bool {
    return regex::emit_tag_open(nfa, rank, group_id, reset_hi, next, out_id);
  };
  auto emit_tag_close = [&](uint16_t rank, uint16_t group_id, uint32_t next,
                            uint32_t &out_id) -> bool {
    return regex::emit_tag_close(nfa, rank, group_id, next, out_id);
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
    case SubmatchKind::BackRef:
      // Backreference patterns execute through match_backtrack, not the NFA.
      LIBC_ASSERT(false);
      return false;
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
      // Pair TagOpen/TagClose around any variable-length non-Group, non-Repeat
      // left operand so left-associative Concat maximises the left subtree's
      // length without emitting unpaired Close events (Group and Repeat nodes
      // already emit their own paired Open/Close tags).
      const bool need_left_tags = l.kind != SubmatchKind::Group &&
                                  l.kind != SubmatchKind::Repeat &&
                                  l.fixed_len == VARIABLE_LEN;
      NfaState mid_st{};
      if (need_left_tags) {
        mid_st.op = NfaOp::TagClose;
        mid_st.rank = ranks[node.a];
      } else {
        mid_st.op = NfaOp::Jump;
      }
      uint32_t mid_s = INVALID_STATE;
      if (!nfa.add_state(mid_st, mid_s))
        return false;
      PatchSlot left_patch = task.entry_patch;
      if (need_left_tags) {
        uint32_t open_s = INVALID_STATE;
        if (!emit_tag_open(ranks[node.a], 0, 0, INVALID_STATE, open_s))
          return false;
        task.entry_patch.apply(nfa, open_s);
        left_patch = {open_s, false};
      }
      if (!tasks.push({node.b, task.next_state, {mid_s, false}},
                      MAX_NFA_STATES) ||
          !tasks.push({node.a, mid_s, left_patch}, MAX_NFA_STATES))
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
    case SubmatchKind::Repeat:
      if (!compile_repeat_task(tree, ranks, min_lens.get(), span_len, nfa,
                               tasks, task, node, rank))
        return false;
      break;
    }
  }
  return nfa.start != INVALID_STATE;
}

// Strict weak ordering on HNode events for compare_histories:
//   1. Subexpression Open/Close (0) before AltLeft/AltRight tie-breakers (1).
//   2. Smaller pre-order AST rank first.
//   3. Larger reverse-walk sequence index (stored in parent) first, placing
//      earlier chronological events before later ones.
bool hnode_cmp_less(const HNode &a, const HNode &b) {
  const bool a_alt =
      a.kind == HEventKind::AltLeft || a.kind == HEventKind::AltRight;
  const bool b_alt =
      b.kind == HEventKind::AltLeft || b.kind == HEventKind::AltRight;
  if (a_alt != b_alt)
    return !a_alt;
  if (a.rank != b.rank)
    return a.rank < b.rank;
  return a.parent > b.parent;
}

// Iterative in-place heapsort (O(n log n) worst-case, O(1) stack).
void sort_hnodes(BoundedVec<HNode> &v) {
  const size_t n = v.len;
  if (n < 2)
    return;
  auto sift_down = [&](size_t start, size_t end) {
    size_t root = start;
    while (root * 2 + 1 < end) {
      size_t child = root * 2 + 1;
      size_t swap_idx = root;
      if (hnode_cmp_less(v[swap_idx], v[child]))
        swap_idx = child;
      if (child + 1 < end && hnode_cmp_less(v[swap_idx], v[child + 1]))
        swap_idx = child + 1;
      if (swap_idx == root)
        return;
      cpp::swap(v[root], v[swap_idx]);
      root = swap_idx;
    }
  };
  for (size_t start = n / 2; start > 0; --start)
    sift_down(start - 1, n);
  for (size_t end = n; end > 1; --end) {
    cpp::swap(v[0], v[end - 1]);
    sift_down(0, end - 1);
  }
}

// Compares two Okui-Suzuki histories h1 and h2 that converged at the same NFA
// state and byte offset.  Returns < 0 if h1 has higher POSIX priority, > 0 if
// h2 has higher priority, 0 if identical, or REG_ESPACE on scratch exhaustion.
LIBC_NOINLINE ErrorOr<int> compare_histories(int32_t h1, int32_t h2,
                                             const BoundedVec<HNode> &arena,
                                             BoundedVec<HNode> &seq1,
                                             BoundedVec<HNode> &seq2) {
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

  // Collect events above lca, reusing the unused parent slot to record reverse
  // walk order (larger value = chronologically earlier event).
  seq1.clear();
  int32_t rev_idx = 0;
  for (int32_t cur = h1; cur != lca;
       cur = arena[static_cast<size_t>(cur)].parent) {
    HNode n = arena[static_cast<size_t>(cur)];
    if (n.kind != HEventKind::IterFirst && n.kind != HEventKind::IterNext) {
      n.parent = rev_idx;
      ++rev_idx;
      if (!seq1.push(n, MAX_HNODES))
        return Error(REG_ESPACE);
    }
  }
  seq2.clear();
  rev_idx = 0;
  for (int32_t cur = h2; cur != lca;
       cur = arena[static_cast<size_t>(cur)].parent) {
    HNode n = arena[static_cast<size_t>(cur)];
    if (n.kind != HEventKind::IterFirst && n.kind != HEventKind::IterNext) {
      n.parent = rev_idx;
      ++rev_idx;
      if (!seq2.push(n, MAX_HNODES))
        return Error(REG_ESPACE);
    }
  }

  // Sort both sequences by (is_alt, rank, chronological_order) so a single
  // O(L1 + L2) merge walk finds the smallest differing pre-order AST rank
  // (Open/Close first, then AltLeft/AltRight tie-breaker).
  sort_hnodes(seq1);
  sort_hnodes(seq2);

  size_t i1 = 0;
  size_t i2 = 0;
  while (i1 < seq1.len || i2 < seq2.len) {
    const bool has1_any = i1 < seq1.len;
    const bool has2_any = i2 < seq2.len;
    const bool alt1 = has1_any && (seq1[i1].kind == HEventKind::AltLeft ||
                                   seq1[i1].kind == HEventKind::AltRight);
    const bool alt2 = has2_any && (seq2[i2].kind == HEventKind::AltLeft ||
                                   seq2[i2].kind == HEventKind::AltRight);
    bool cur_alt = false;
    uint16_t cur_rank = INVALID_RANK;
    if (has1_any && has2_any) {
      if (alt1 != alt2) {
        cur_alt = !alt1 ? alt1 : alt2;
        cur_rank = !alt1 ? seq1[i1].rank : seq2[i2].rank;
      } else {
        cur_alt = alt1;
        cur_rank = cpp::min(seq1[i1].rank, seq2[i2].rank);
      }
    } else if (has1_any) {
      cur_alt = alt1;
      cur_rank = seq1[i1].rank;
    } else {
      cur_alt = alt2;
      cur_rank = seq2[i2].rank;
    }

    auto matches_key = [&](const BoundedVec<HNode> &seq, size_t idx) {
      if (idx >= seq.len)
        return false;
      const bool is_alt = seq[idx].kind == HEventKind::AltLeft ||
                          seq[idx].kind == HEventKind::AltRight;
      return is_alt == cur_alt && seq[idx].rank == cur_rank;
    };

    while (true) {
      const bool h1_in = matches_key(seq1, i1);
      const bool h2_in = matches_key(seq2, i2);
      if (!h1_in && !h2_in)
        break;
      if (!cur_alt) {
        if (h1_in && h2_in) {
          const HNode &e1 = seq1[i1];
          const HNode &e2 = seq2[i2];
          if (e1.kind == e2.kind && e1.pos == e2.pos) {
            ++i1;
            ++i2;
            continue;
          }
          if (e1.kind == HEventKind::Close && e2.kind == HEventKind::Close)
            return (e1.pos > e2.pos) ? -1 : 1;
          if (e1.kind == HEventKind::Open && e2.kind == HEventKind::Open)
            return (e1.pos < e2.pos) ? -1 : 1;
          // One side closed an already-open subexpression while the other
          // opened it: still-open wins over early close.
          return (e1.kind == HEventKind::Close) ? 1 : -1;
        }
        // Exactly one side has a remaining event at rank cur_rank:
        // - Close: that side closed an already-open subexpression early while
        //   the other side is still inside it (longer), so the other side wins.
        // - Open: that side entered/matched the subexpression while the other
        //   bypassed it, so matching beats bypassing.
        const HNode &e = h1_in ? seq1[i1] : seq2[i2];
        if (e.kind == HEventKind::Close)
          return h1_in ? 1 : -1;
        return h1_in ? -1 : 1;
      }
      // Tie-breaker when all subexpression spans are identical: prefer the left
      // branch of the outermost differing Alt.
      if (h1_in && h2_in) {
        if (seq1[i1].kind == seq2[i2].kind) {
          ++i1;
          ++i2;
          continue;
        }
        return (seq1[i1].kind == HEventKind::AltLeft) ? -1 : 1;
      }
      return h1_in ? -1 : 1;
    }
  }
  return 0;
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
  BoundedVec<uint32_t> free_slots;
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
    free_slots.clear();
    tag_slot_used = 0;
  }

  LIBC_NOINLINE bool alloc_slot(uint32_t &out_slot) {
    if (!free_slots.empty()) {
      out_slot = free_slots.pop();
      return true;
    }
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

  void release_slot(uint32_t slot) { (void)free_slots.push(slot, max_slots); }

  int32_t *slot_ptr(uint32_t slot) {
    return tags.get() + static_cast<size_t>(slot) * tag_stride;
  }
  const int32_t *slot_ptr(uint32_t slot) const {
    return tags.get() + static_cast<size_t>(slot) * tag_stride;
  }
};

// Reusable scratch buffers for compact_history_arena so repeated compactions
// inside long multi-thread matches perform zero extra heap allocations.
struct HistoryCompactScratch {
  cpp::unique_ptr<int32_t[]> chain_id;
  cpp::unique_ptr<int32_t[]> new_id;
  cpp::unique_ptr<uint32_t[]> out_deg;
  cpp::unique_ptr<uint8_t[]> is_tip;
  size_t node_cap = 0;
  cpp::unique_ptr<uint64_t[]> key_ht;
  cpp::unique_ptr<int32_t[]> key_chain;
  size_t ht_cap = 0;
  cpp::unique_ptr<uint16_t[]> min_rank;
  cpp::unique_ptr<int32_t[]> min_node;
  size_t chain_cap = 0;

  bool ensure_nodes(size_t n) {
    if (n > node_cap) {
      size_t nc = node_cap == 0 ? 256 : node_cap;
      while (nc < n)
        nc *= 2;
      if (nc > MAX_HNODES)
        nc = MAX_HNODES;
      auto cid = make_unique_for_overwrite<int32_t[]>(nc);
      auto nid = make_unique_for_overwrite<int32_t[]>(nc);
      auto deg = make_unique_for_overwrite<uint32_t[]>(nc);
      auto tip = make_unique_for_overwrite<uint8_t[]>(nc);
      if (!cid || !nid || !deg || !tip)
        return false;
      chain_id = cid.take_unique();
      new_id = nid.take_unique();
      out_deg = deg.take_unique();
      is_tip = tip.take_unique();
      node_cap = nc;
    }
    size_t hc = 512;
    while (hc < n * 2)
      hc *= 2;
    if (hc > ht_cap) {
      auto kh = make_unique_for_overwrite<uint64_t[]>(hc);
      auto kc = make_unique_for_overwrite<int32_t[]>(hc);
      if (!kh || !kc)
        return false;
      key_ht = kh.take_unique();
      key_chain = kc.take_unique();
      ht_cap = hc;
    }
    return true;
  }

  bool ensure_chains(size_t nchains) {
    if (nchains > chain_cap) {
      size_t cc = chain_cap == 0 ? 32 : chain_cap;
      while (cc < nchains)
        cc *= 2;
      auto mr = make_unique_for_overwrite<uint16_t[]>(cc);
      auto mn = make_unique_for_overwrite<int32_t[]>(cc);
      if (!mr || !mn)
        return false;
      min_rank = mr.take_unique();
      min_node = mn.take_unique();
      chain_cap = cc;
    }
    return true;
  }
};

// Compacts the HNode arena between byte steps.  Retains only nodes strictly
// above the global LCA of active threads, drops dead IterFirst/IterNext nodes
// (never read after advancing to the next byte), partitions the active history
// tree into maximal non-branching chains (whose nodes share the exact same set
// S of active descendant threads), and for each chain retains only events
// shared with another chain plus the earliest chain-unique Open/Close event at
// minimum rank r_min.  Any comparison within S has LCA at or below the chain's
// bottom (skipping the chain), and any comparison between S and non-S must
// terminate at or before that chain-unique event because all future events have
// pos > current_pos and compare_histories orders Open/Close before Alt.
LIBC_NOINLINE bool compact_history_arena(BoundedVec<HNode> &arena,
                                         ThreadList &active,
                                         HistoryCompactScratch &cs) {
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

  const size_t n = arena.len;
  if (n == 0)
    return true;
  const size_t nthreads = active.threads.len;
  if (!cs.ensure_nodes(n))
    return false;

  constexpr int32_t CHAIN_UNSEEN = -1;
  constexpr int32_t CHAIN_SHARED = -2;
  for (size_t i = 0; i < n; ++i) {
    cs.chain_id[i] = CHAIN_UNSEEN;
    cs.out_deg[i] = 0;
    cs.is_tip[i] = 0;
  }

  // Mark every reachable node strictly above lca and count reachable children.
  for (size_t t = 0; t < nthreads; ++t) {
    const int32_t h = active.threads[t].hist;
    if (h > lca && h != -1)
      cs.is_tip[static_cast<size_t>(h)] = 1;
    for (int32_t cur = h; cur > lca && cur != -1;) {
      if (cs.chain_id[static_cast<size_t>(cur)] != CHAIN_UNSEEN)
        break;
      cs.chain_id[static_cast<size_t>(cur)] = CHAIN_SHARED;
      const int32_t p = arena[static_cast<size_t>(cur)].parent;
      if (p > lca && p != -1)
        ++cs.out_deg[static_cast<size_t>(p)];
      cur = p;
    }
  }

  // Partition reachable nodes into maximal non-branching chains in reverse
  // chronological order (children always have index > parent), using new_id
  // temporarily to pass a single child's chain ID up to its parent.
  int32_t num_chains = 0;
  for (size_t idx = n; idx > 0; --idx) {
    const size_t i = idx - 1;
    if (cs.chain_id[i] == CHAIN_UNSEEN)
      continue;
    if (cs.is_tip[i] || cs.out_deg[i] != 1)
      cs.chain_id[i] = num_chains++;
    else
      cs.chain_id[i] = cs.new_id[i];
    const int32_t p = arena[i].parent;
    if (p > lca && p != -1)
      cs.new_id[static_cast<size_t>(p)] = cs.chain_id[i];
  }

  if (num_chains == 0) {
    arena.clear();
    for (size_t t = 0; t < nthreads; ++t)
      active.threads[t].hist = -1;
    return true;
  }
  if (!cs.ensure_chains(static_cast<size_t>(num_chains)))
    return false;

  size_t hc = 512;
  while (hc < n * 2)
    hc *= 2;
  const size_t mask = hc - 1;
  for (size_t i = 0; i < hc; ++i)
    cs.key_ht[i] = 0;

  auto hash64 = [](uint64_t x) -> size_t {
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdULL;
    x ^= x >> 33;
    return static_cast<size_t>(x);
  };

  auto event_key = [](const HNode &node) -> uint64_t {
    return (uint64_t(1) << 63) | (uint64_t(node.pos) << 24) |
           (uint64_t(node.rank) << 8) | static_cast<uint64_t>(node.kind);
  };

  // Identify Open/Close (kind, rank, pos) events occurring in more than one
  // maximal chain so they are preserved as CHAIN_SHARED.
  for (size_t i = 0; i < n; ++i) {
    const int32_t cid = cs.chain_id[i];
    if (cid < 0)
      continue;
    const HNode &node = arena[i];
    if (node.kind != HEventKind::Open && node.kind != HEventKind::Close)
      continue;
    const uint64_t key = event_key(node);
    size_t slot = hash64(key) & mask;
    while (cs.key_ht[slot] != 0 && cs.key_ht[slot] != key)
      slot = (slot + 1) & mask;
    if (cs.key_ht[slot] == 0) {
      cs.key_ht[slot] = key;
      cs.key_chain[slot] = cid;
    } else if (cs.key_chain[slot] != cid) {
      cs.key_chain[slot] = CHAIN_SHARED;
    }
  }

  for (int32_t c = 0; c < num_chains; ++c) {
    cs.min_rank[static_cast<size_t>(c)] = INVALID_RANK;
    cs.min_node[static_cast<size_t>(c)] = -1;
  }

  // Upgrade cross-chain matching Open/Close events to CHAIN_SHARED, and for
  // each chain record its earliest chain-unique Open/Close node of minimum
  // rank.
  for (size_t i = 0; i < n; ++i) {
    const int32_t cid = cs.chain_id[i];
    if (cid < 0)
      continue;
    const HNode &node = arena[i];
    if (node.kind != HEventKind::Open && node.kind != HEventKind::Close)
      continue;
    const uint64_t key = event_key(node);
    size_t slot = hash64(key) & mask;
    while (cs.key_ht[slot] != key)
      slot = (slot + 1) & mask;
    if (cs.key_chain[slot] == CHAIN_SHARED) {
      cs.chain_id[i] = CHAIN_SHARED;
    } else {
      const size_t c = static_cast<size_t>(cid);
      if (node.rank < cs.min_rank[c]) {
        cs.min_rank[c] = node.rank;
        cs.min_node[c] = static_cast<int32_t>(i);
      }
    }
  }

  // Walk chronologically (parent < i) to filter dead/unreachable nodes and
  // splice parent pointers in one linear pass.
  size_t write_idx = 0;
  for (size_t i = 0; i < n; ++i) {
    const HNode node = arena[i];
    const int32_t mapped_parent =
        (node.parent > lca && node.parent != -1)
            ? cs.new_id[static_cast<size_t>(node.parent)]
            : -1;
    const int32_t cid = cs.chain_id[i];
    bool keep = false;
    if (cid != CHAIN_UNSEEN && node.kind != HEventKind::IterFirst &&
        node.kind != HEventKind::IterNext) {
      if (cid == CHAIN_SHARED) {
        keep = true;
      } else {
        const size_t c = static_cast<size_t>(cid);
        if (static_cast<int32_t>(i) == cs.min_node[c]) {
          keep = true;
        } else if (cs.min_node[c] == -1 &&
                   (node.kind == HEventKind::AltLeft ||
                    node.kind == HEventKind::AltRight)) {
          keep = true;
        }
      }
    }
    if (!keep) {
      cs.new_id[i] = mapped_parent;
    } else {
      HNode out = node;
      out.parent = mapped_parent;
      cs.new_id[i] = static_cast<int32_t>(write_idx);
      arena[write_idx] = out;
      ++write_idx;
    }
  }
  arena.len = write_idx;
  for (size_t i = 0; i < nthreads; ++i) {
    const int32_t h = active.threads[i].hist;
    active.threads[i].hist =
        (h > lca && h != -1) ? cs.new_id[static_cast<size_t>(h)] : -1;
  }
  return true;
}

struct EpsWorkItem {
  uint32_t state;
  int32_t hist;
  uint32_t tag_slot;
};

// Heap-allocated scratch state for run_submatch_nfa so its stack frame stays
// well within 256 bytes even at -O2.
struct SubmatchScratch {
  ThreadList curr;
  ThreadList next;
  ThreadList eps_pool;
  BoundedVec<HNode> h_arena;
  HistoryCompactScratch h_compact;
  BoundedVec<HNode> cmp_seq1;
  BoundedVec<HNode> cmp_seq2;
  BoundedVec<EpsWorkItem> eps_work;
  cpp::unique_ptr<int32_t[]> state_slot;
  cpp::unique_ptr<uint32_t[]> eps_seen_gen;
  cpp::unique_ptr<int32_t[]> eps_best_hist;
  cpp::unique_ptr<int32_t[]> best_match_tags;
  size_t nstates = 0;
  size_t tracked_groups = 0;
  size_t span_len = 0;
  uint32_t eps_gen = 0;
  int32_t best_match_hist = -1;
  bool found_match = false;

  LIBC_NOINLINE bool init_buffers(size_t n_states, size_t n_groups,
                                  size_t s_len) {
    nstates = n_states;
    tracked_groups = n_groups;
    span_len = s_len;
    const size_t per_list_budget = MAX_SUBMATCH_BYTES / 3;
    if (!curr.init(tracked_groups, per_list_budget) ||
        !next.init(tracked_groups, per_list_budget) ||
        !eps_pool.init(tracked_groups, per_list_budget))
      return false;
    {
      auto p = make_unique_for_overwrite<int32_t[]>(nstates);
      if (!p)
        return false;
      state_slot = p.take_unique();
    }
    {
      auto p = make_unique_for_overwrite<uint32_t[]>(nstates);
      if (!p)
        return false;
      eps_seen_gen = p.take_unique();
    }
    {
      auto p = make_unique_for_overwrite<int32_t[]>(nstates);
      if (!p)
        return false;
      eps_best_hist = p.take_unique();
    }
    {
      auto p = make_unique_for_overwrite<int32_t[]>(curr.tag_stride);
      if (!p)
        return false;
      best_match_tags = p.take_unique();
    }
    for (size_t i = 0; i < nstates; ++i) {
      state_slot[i] = -1;
      eps_seen_gen[i] = 0;
      eps_best_hist[i] = -1;
    }
    return true;
  }

  bool push_hnode(int32_t parent, uint32_t pos, uint16_t rank, HEventKind kind,
                  int32_t &out_h) {
    if (h_arena.len >= MAX_HNODES)
      return false;
    out_h = static_cast<int32_t>(h_arena.len);
    return h_arena.push({parent, pos, rank, kind, 0}, MAX_HNODES);
  }

  void copy_tags(int32_t *dst, const int32_t *src) const {
    for (size_t i = 0; i < curr.tag_stride; ++i)
      dst[i] = src[i];
  }

  LIBC_NOINLINE bool enqueue_eps(const SubmatchNFA &nfa, uint32_t st,
                                 int32_t hist, uint32_t slot) {
    if (st == INVALID_STATE) {
      eps_pool.release_slot(slot);
      return true;
    }
    const NfaOp op = nfa.states[st].op;
    // Deduplicate intermediate epsilon states (except IterExit, where
    // start_pos == pos checks depend on the thread's IterEnter history).
    if (op != NfaOp::Literal && op != NfaOp::ByteSet && op != NfaOp::Match &&
        op != NfaOp::IterExit) {
      if (eps_seen_gen[st] == eps_gen) {
        auto cmp = compare_histories(hist, eps_best_hist[st], h_arena, cmp_seq1,
                                     cmp_seq2);
        if (!cmp.has_value()) {
          eps_pool.release_slot(slot);
          return false;
        }
        if (cmp.value() >= 0) {
          eps_pool.release_slot(slot);
          return true;
        }
      }
      eps_seen_gen[st] = eps_gen;
      eps_best_hist[st] = hist;
    }
    if (!eps_work.push({st, hist, slot}, MAX_NFA_STATES * 4)) {
      eps_pool.release_slot(slot);
      return false;
    }
    return true;
  }

  // Expands epsilon transitions from eps_work at byte offset pos into dst.
  LIBC_NOINLINE MatchResult expand_epsilon(const SubmatchNFA &nfa,
                                           cpp::string_view input,
                                           size_t span_start, int cflags,
                                           int eflags, uint32_t pos,
                                           ThreadList &dst) {
    ++eps_gen;
    if (eps_gen == 0) {
      for (size_t i = 0; i < nstates; ++i)
        eps_seen_gen[i] = 0;
      eps_gen = 1;
    }
    const uint8_t ctx = anchor_ctx_at(input, span_start + pos, cflags, eflags);

    while (!eps_work.empty()) {
      EpsWorkItem item = eps_work.pop();
      const NfaState &st = nfa.states[item.state];
      switch (st.op) {
      case NfaOp::Dead:
        eps_pool.release_slot(item.tag_slot);
        break;
      case NfaOp::Match:
        if (pos == span_len) {
          bool take = !found_match;
          if (!take) {
            auto cmp = compare_histories(item.hist, best_match_hist, h_arena,
                                         cmp_seq1, cmp_seq2);
            if (!cmp.has_value())
              return MatchResult::OutOfMemory;
            take = cmp.value() < 0;
          }
          if (take) {
            found_match = true;
            best_match_hist = item.hist;
            copy_tags(best_match_tags.get(), eps_pool.slot_ptr(item.tag_slot));
          }
        }
        eps_pool.release_slot(item.tag_slot);
        break;
      case NfaOp::Literal:
      case NfaOp::ByteSet: {
        if (pos == span_len) {
          eps_pool.release_slot(item.tag_slot);
          break;
        }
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
          auto cmp = compare_histories(item.hist, cur_t.hist, h_arena, cmp_seq1,
                                       cmp_seq2);
          if (!cmp.has_value())
            return MatchResult::OutOfMemory;
          if (cmp.value() < 0) {
            cur_t.hist = item.hist;
            copy_tags(dst.slot_ptr(cur_t.tag_slot),
                      eps_pool.slot_ptr(item.tag_slot));
          }
        }
        eps_pool.release_slot(item.tag_slot);
        break;
      }
      case NfaOp::Anchor:
        if ((ctx & st.aux) == st.aux) {
          if (!enqueue_eps(nfa, st.out1, item.hist, item.tag_slot))
            return MatchResult::OutOfMemory;
        } else {
          eps_pool.release_slot(item.tag_slot);
        }
        break;
      case NfaOp::Jump:
        if (!enqueue_eps(nfa, st.out1, item.hist, item.tag_slot))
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
        // Each work item owns its eps_pool slot exclusively; clone only when
        // both branches exist so linear TagOpen/TagClose/ResetGroups mutate in
        // place without allocating.
        if (st.out2 != INVALID_STATE && st.out1 != INVALID_STATE) {
          uint32_t slot2 = 0;
          if (!eps_pool.alloc_slot(slot2))
            return MatchResult::OutOfMemory;
          copy_tags(eps_pool.slot_ptr(slot2), eps_pool.slot_ptr(item.tag_slot));
          // Push out2 first so LIFO explores higher-priority out1 first.
          if (!enqueue_eps(nfa, st.out2, h2, slot2) ||
              !enqueue_eps(nfa, st.out1, h1, item.tag_slot))
            return MatchResult::OutOfMemory;
        } else if (st.out1 != INVALID_STATE) {
          if (!enqueue_eps(nfa, st.out1, h1, item.tag_slot))
            return MatchResult::OutOfMemory;
        } else if (st.out2 != INVALID_STATE) {
          if (!enqueue_eps(nfa, st.out2, h2, item.tag_slot))
            return MatchResult::OutOfMemory;
        } else {
          eps_pool.release_slot(item.tag_slot);
        }
        break;
      }
      case NfaOp::TagOpen: {
        int32_t nh = item.hist;
        if (!push_hnode(item.hist, pos, st.rank, HEventKind::Open, nh))
          return MatchResult::OutOfMemory;
        const uint16_t gid = static_cast<uint16_t>(st.val & 0xFFFFu);
        const uint16_t g_last = static_cast<uint16_t>((st.val >> 16) & 0xFFFFu);
        if (gid > 0 && gid <= tracked_groups) {
          int32_t *t = eps_pool.slot_ptr(item.tag_slot);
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
        if (!enqueue_eps(nfa, st.out1, nh, item.tag_slot))
          return MatchResult::OutOfMemory;
        break;
      }
      case NfaOp::TagClose: {
        int32_t nh = item.hist;
        if (!push_hnode(item.hist, pos, st.rank, HEventKind::Close, nh))
          return MatchResult::OutOfMemory;
        const uint16_t gid = static_cast<uint16_t>(st.val & 0xFFFFu);
        if (gid > 0 && gid <= tracked_groups) {
          int32_t *t = eps_pool.slot_ptr(item.tag_slot);
          t[(gid - 1) * 2 + 1] = static_cast<int32_t>(pos);
        }
        if (!enqueue_eps(nfa, st.out1, nh, item.tag_slot))
          return MatchResult::OutOfMemory;
        break;
      }
      case NfaOp::ResetGroups: {
        const uint16_t g_first = static_cast<uint16_t>(st.val & 0xFFFFu);
        const uint16_t g_last = static_cast<uint16_t>((st.val >> 16) & 0xFFFFu);
        if (g_first > 0 && g_first <= tracked_groups) {
          int32_t *t = eps_pool.slot_ptr(item.tag_slot);
          const uint16_t reset_end =
              cpp::min(g_last, static_cast<uint16_t>(tracked_groups));
          for (uint16_t g = g_first; g <= reset_end; ++g) {
            t[(g - 1) * 2] = UNSET_TAG;
            t[(g - 1) * 2 + 1] = UNSET_TAG;
          }
        }
        if (!enqueue_eps(nfa, st.out1, item.hist, item.tag_slot))
          return MatchResult::OutOfMemory;
        break;
      }
      case NfaOp::IterEnter: {
        int32_t nh = item.hist;
        const HEventKind ek =
            st.aux != 0 ? HEventKind::IterFirst : HEventKind::IterNext;
        if (!push_hnode(item.hist, pos, st.rank, ek, nh))
          return MatchResult::OutOfMemory;
        if (!enqueue_eps(nfa, st.out1, nh, item.tag_slot))
          return MatchResult::OutOfMemory;
        break;
      }
      case NfaOp::IterExit: {
        const int empty_kind =
            check_empty_iter(item.hist, st.rank, pos, h_arena);
        if (empty_kind == 2) {
          eps_pool.release_slot(item.tag_slot);
          break; // Forbidden empty subsequent iteration.
        }
        if (empty_kind == 1) {
          // Empty first iteration may exit once, never loop.
          if (!enqueue_eps(nfa, st.out2, item.hist, item.tag_slot))
            return MatchResult::OutOfMemory;
        } else if (st.out2 != INVALID_STATE && st.out1 != INVALID_STATE) {
          // Non-empty iteration may exit or continue looping.
          uint32_t slot2 = 0;
          if (!eps_pool.alloc_slot(slot2))
            return MatchResult::OutOfMemory;
          copy_tags(eps_pool.slot_ptr(slot2), eps_pool.slot_ptr(item.tag_slot));
          if (!enqueue_eps(nfa, st.out2, item.hist, slot2) ||
              !enqueue_eps(nfa, st.out1, item.hist, item.tag_slot))
            return MatchResult::OutOfMemory;
        } else if (st.out1 != INVALID_STATE) {
          if (!enqueue_eps(nfa, st.out1, item.hist, item.tag_slot))
            return MatchResult::OutOfMemory;
        } else if (st.out2 != INVALID_STATE) {
          if (!enqueue_eps(nfa, st.out2, item.hist, item.tag_slot))
            return MatchResult::OutOfMemory;
        } else {
          eps_pool.release_slot(item.tag_slot);
        }
        break;
      }
      }
    }

    // Clear touched state_slot entries for the next byte step.
    for (size_t i = 0; i < dst.threads.len; ++i)
      state_slot[dst.threads[i].state] = -1;
    return MatchResult::Match;
  }
};

MatchResult run_submatch_nfa(const SubmatchNFA &nfa, const SubmatchTree &tree,
                             cpp::string_view input, MatchSpan span,
                             regoff_t base_offset, int cflags, int eflags,
                             cpp::span<regmatch_t> pmatch) {
  const size_t span_len = span.end - span.start;
  if (span_len >= static_cast<size_t>(cpp::numeric_limits<int32_t>::max()))
    return MatchResult::OutOfMemory;

  const size_t tracked_groups = cpp::min(pmatch.size() - 1, tree.num_groups());
  const size_t nstates = nfa.states.len;
  auto scratch_ptr = make_unique<SubmatchScratch>();
  if (!scratch_ptr)
    return MatchResult::OutOfMemory;
  SubmatchScratch &sc = *scratch_ptr;
  if (!sc.init_buffers(nstates, tracked_groups, span_len))
    return MatchResult::OutOfMemory;

  // Seed initial thread at nfa.start with all group tags unset (-1).
  uint32_t init_slot = 0;
  if (!sc.eps_pool.alloc_slot(init_slot))
    return MatchResult::OutOfMemory;
  int32_t *init_tags = sc.eps_pool.slot_ptr(init_slot);
  for (size_t i = 0; i < sc.eps_pool.tag_stride; ++i)
    init_tags[i] = UNSET_TAG;

  if (!sc.eps_work.push({nfa.start, -1, init_slot}, MAX_NFA_STATES * 4))
    return MatchResult::OutOfMemory;
  MatchResult r =
      sc.expand_epsilon(nfa, input, span.start, cflags, eflags, 0, sc.curr);
  if (r != MatchResult::Match)
    return r;

  // Step through each byte of the already-isolated match slice [span.start,
  // span.end).
  size_t h_compact_threshold = 256;
  for (size_t i = 0; i < span_len; ++i) {
    const uint8_t c = static_cast<uint8_t>(input[span.start + i]);
    const uint32_t next_pos = static_cast<uint32_t>(i + 1);
    sc.next.clear();
    sc.eps_pool.clear();
    sc.eps_work.clear();

    for (size_t t = 0; t < sc.curr.threads.len; ++t) {
      const Thread &th = sc.curr.threads[t];
      const NfaState &st = nfa.states[th.state];
      bool matched = false;
      if (st.op == NfaOp::Literal)
        matched = (c == static_cast<uint8_t>(st.val) || c == st.aux);
      else if (st.op == NfaOp::ByteSet)
        matched = tree.get_byte_set(st.val).test(c);
      if (!matched)
        continue;
      uint32_t eslot = 0;
      if (!sc.eps_pool.alloc_slot(eslot))
        return MatchResult::OutOfMemory;
      sc.copy_tags(sc.eps_pool.slot_ptr(eslot), sc.curr.slot_ptr(th.tag_slot));
      if (!sc.eps_work.push({st.out1, th.hist, eslot}, MAX_NFA_STATES * 4))
        return MatchResult::OutOfMemory;
    }

    r = sc.expand_epsilon(nfa, input, span.start, cflags, eflags, next_pos,
                          sc.next);
    if (r != MatchResult::Match)
      return r;

    cpp::swap(sc.curr.threads.data, sc.next.threads.data);
    cpp::swap(sc.curr.threads.len, sc.next.threads.len);
    cpp::swap(sc.curr.threads.cap, sc.next.threads.cap);
    cpp::swap(sc.curr.tags, sc.next.tags);
    cpp::swap(sc.curr.tag_slot_cap, sc.next.tag_slot_cap);
    cpp::swap(sc.curr.tag_slot_used, sc.next.tag_slot_used);

    // Compact or reset history arena between bytes with a geometric threshold
    // so long deterministic and early-diverging multi-thread matches stay
    // O(1) in both history memory and amortized compaction work.
    if (next_pos < span_len &&
        (sc.curr.threads.len <= 1 || sc.h_arena.len >= h_compact_threshold)) {
      if (!compact_history_arena(sc.h_arena, sc.curr, sc.h_compact))
        return MatchResult::OutOfMemory;
      h_compact_threshold =
          cpp::min(MAX_HNODES, cpp::max(size_t(256), sc.h_arena.len * 2));
    }
  }

  if (!sc.found_match)
    return MatchResult::NoMatch;

  for (size_t g = 1; g <= tracked_groups; ++g) {
    const int32_t so = sc.best_match_tags[(g - 1) * 2];
    const int32_t eo = sc.best_match_tags[(g - 1) * 2 + 1];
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

ErrorOr<uint32_t> SubmatchTree::intern_byte_set(const ByteSet &bs) {
  for (size_t i = 0; i < byte_set_count; ++i) {
    if (byte_sets[i] == bs)
      return static_cast<uint32_t>(i);
  }
  if (byte_set_count >= MAX_NODES)
    return Error(REG_ESPACE);
  if (byte_set_count == byte_set_capacity) {
    size_t new_cap = byte_set_capacity == 0 ? 8 : byte_set_capacity;
    if (byte_set_capacity > 0) {
      if (mul_overflow(new_cap, size_t(2), new_cap) || new_cap > MAX_NODES)
        new_cap = MAX_NODES;
    }
    auto new_sets = make_unique_for_overwrite<ByteSet[]>(new_cap);
    if (!new_sets)
      return Error(REG_ESPACE);
    for (size_t i = 0; i < byte_set_count; ++i)
      new_sets[i] = byte_sets[i];
    byte_sets = new_sets.take_unique();
    byte_set_capacity = new_cap;
  }
  const uint32_t id = static_cast<uint32_t>(byte_set_count);
  byte_sets[id] = bs;
  ++byte_set_count;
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
  case ExprKind::ByteSet: {
    n.kind = SubmatchKind::ByteSet;
    n.fixed_len = 1;
    auto bs_id = intern_byte_set(pool.get_byte_set(e.byte_set_id));
    if (!bs_id.has_value())
      return Error(bs_id.error());
    n.a = bs_id.value();
    break;
  }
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

ErrorOr<SubmatchId> SubmatchTree::make_backref(uint16_t group_id) {
  SubmatchNode n{};
  n.kind = SubmatchKind::BackRef;
  n.flags = SubmatchNode::FLAG_CAN_MATCH_EMPTY | SubmatchNode::FLAG_HAS_BACKREF;
  n.fixed_len = VARIABLE_LEN;
  n.a = group_id;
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
  n.flags =
      ((l.can_match_empty() && r.can_match_empty())
           ? SubmatchNode::FLAG_CAN_MATCH_EMPTY
           : 0) |
      ((l.has_backrefs() || r.has_backrefs()) ? SubmatchNode::FLAG_HAS_BACKREF
                                              : 0);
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
  n.flags =
      ((l.can_match_empty() || r.can_match_empty())
           ? SubmatchNode::FLAG_CAN_MATCH_EMPTY
           : 0) |
      ((l.has_backrefs() || r.has_backrefs()) ? SubmatchNode::FLAG_HAS_BACKREF
                                              : 0);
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
  if (min == 0 && max == 0)
    return make_empty_str();
  const SubmatchNode b = get(body);
  if (min == 1 && max == 1)
    return body;
  SubmatchNode n{};
  n.kind = SubmatchKind::Repeat;
  n.flags =
      ((min == 0 || b.can_match_empty()) ? SubmatchNode::FLAG_CAN_MATCH_EMPTY
                                         : 0) |
      (b.has_backrefs() ? SubmatchNode::FLAG_HAS_BACKREF : 0);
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

// =============================================================================
// One-Pass Deterministic Submatch DFA Fast Path
// =============================================================================

namespace {

static constexpr size_t ONE_PASS_MAX_GROUPS = 16;
static constexpr size_t ONE_PASS_MAX_STATES = 256;
static constexpr size_t ONE_PASS_MAX_CELLS = 4096;
static constexpr uint16_t ONE_PASS_DEAD = 0xFFFFu;

struct OnePassCell {
  uint16_t next = ONE_PASS_DEAD;
  uint16_t reset_mask = 0;
  uint32_t tag_mask = 0;
};
static_assert(sizeof(OnePassCell) == 8);

struct OnePassMatch {
  uint16_t reset_mask = 0;
  uint16_t valid = 0;
  uint32_t tag_mask = 0;
};
static_assert(sizeof(OnePassMatch) == 8);

struct OnePassDFA {
  cpp::array<uint8_t, 256> bytemap{};
  cpp::unique_ptr<OnePassCell[]> table;
  cpp::unique_ptr<OnePassMatch[]> match_ops;
  uint16_t num_states = 0;
  uint16_t num_classes = 0;
};

LIBC_NOINLINE void refine_onepass_bytemap(const ByteSet &bs,
                                          cpp::array<uint8_t, 256> &bytemap,
                                          uint16_t &num_classes) {
  if (num_classes >= 256)
    return;
  ByteSet has_in;
  ByteSet has_out;
  for (size_t b = 0; b < 256; ++b) {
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
      for (size_t b = 0; b < 256; ++b) {
        if (bytemap[b] == c && bs.test(b))
          bytemap[b] = new_c;
      }
    }
  }
}

bool is_unconditional_match_suffix(const SubmatchNFA &nfa, uint32_t start_id) {
  uint32_t cur = start_id;
  for (size_t steps = 0; steps <= nfa.states.len && cur < nfa.states.len;
       ++steps) {
    const NfaState &st = nfa.states[cur];
    switch (st.op) {
    case NfaOp::Match:
      return true;
    case NfaOp::Jump:
    case NfaOp::TagOpen:
    case NfaOp::TagClose:
    case NfaOp::ResetGroups:
    case NfaOp::Anchor:
      cur = st.out1;
      break;
    case NfaOp::Dead:
    case NfaOp::Literal:
    case NfaOp::ByteSet:
    case NfaOp::Split:
    case NfaOp::IterEnter:
    case NfaOp::IterExit:
      return false;
    }
  }
  return false;
}

struct OnePassDfsFrame {
  uint32_t id;
  uint16_t reset_mask;
  uint32_t tag_mask;
  bool branched;
};

LIBC_NOINLINE uint16_t compute_onepass_classes(
    const SubmatchNFA &nfa, const SubmatchTree &tree,
    cpp::array<uint8_t, 256> &bytemap) {
  for (size_t b = 0; b < 256; ++b)
    bytemap[b] = 0;
  uint16_t num_classes = 1;
  for (size_t i = 0; i < nfa.states.len; ++i) {
    const NfaState &st = nfa.states[i];
    if (st.op == NfaOp::Literal) {
      ByteSet bs;
      bs.set(static_cast<uint8_t>(st.val));
      bs.set(st.aux);
      refine_onepass_bytemap(bs, bytemap, num_classes);
    } else if (st.op == NfaOp::ByteSet) {
      refine_onepass_bytemap(tree.get_byte_set(st.val), bytemap, num_classes);
    }
  }
  return num_classes;
}

LIBC_NOINLINE bool fill_onepass_consuming_row(
    const NfaState &st, const SubmatchTree &tree,
    const cpp::array<uint8_t, 256> &bytemap, uint16_t num_classes,
    uint16_t state_idx, uint16_t dst, uint16_t reset_mask, uint32_t tag_mask,
    OnePassCell *table_buf) {
  ByteSet matched_cls;
  if (st.op == NfaOp::Literal) {
    matched_cls.set(bytemap[static_cast<uint8_t>(st.val)]);
    matched_cls.set(bytemap[st.aux]);
  } else {
    const ByteSet &bs = tree.get_byte_set(st.val);
    for (size_t b = 0; b < 256; ++b)
      if (bs.test(b))
        matched_cls.set(bytemap[b]);
  }
  const size_t row_off = static_cast<size_t>(state_idx) * num_classes;
  for (uint16_t cls = 0; cls < num_classes; ++cls) {
    if (!matched_cls.test(cls))
      continue;
    if (table_buf[row_off + cls].next != ONE_PASS_DEAD)
      return false; // Ambiguous transition on class cls: not one-pass.
    table_buf[row_off + cls] = {dst, reset_mask, tag_mask};
  }
  return true;
}

struct OnePassScratch {
  cpp::unique_ptr<uint16_t[]> nfa_to_op;
  cpp::unique_ptr<uint8_t[]> visited;
  cpp::unique_ptr<uint32_t[]> entries;
  cpp::unique_ptr<OnePassCell[]> table_buf;
  cpp::unique_ptr<OnePassMatch[]> match_buf;
  BoundedVec<OnePassDfsFrame> stk;

  LIBC_NOINLINE bool init(size_t nfa_n, size_t max_states,
                          uint16_t num_classes) {
    auto a = make_unique_for_overwrite<uint16_t[]>(nfa_n);
    if (!a)
      return false;
    auto b = make_unique_for_overwrite<uint8_t[]>(nfa_n);
    if (!b)
      return false;
    auto c = make_unique_for_overwrite<uint32_t[]>(max_states);
    if (!c)
      return false;
    auto d = make_unique<OnePassCell[]>(max_states * num_classes);
    if (!d)
      return false;
    auto e = make_unique<OnePassMatch[]>(max_states);
    if (!e)
      return false;
    nfa_to_op = a.take_unique();
    visited = b.take_unique();
    entries = c.take_unique();
    table_buf = d.take_unique();
    match_buf = e.take_unique();
    for (size_t i = 0; i < nfa_n; ++i)
      nfa_to_op[i] = ONE_PASS_DEAD;
    return true;
  }
};

LIBC_NOINLINE bool finalize_onepass_tables(const OnePassScratch &sc,
                                           uint16_t num_st,
                                           uint16_t num_classes,
                                           OnePassDFA &out) {
  auto compact_table =
      make_unique_for_overwrite<OnePassCell[]>(static_cast<size_t>(num_st) *
                                               num_classes);
  if (!compact_table)
    return false;
  auto compact_match = make_unique_for_overwrite<OnePassMatch[]>(num_st);
  if (!compact_match)
    return false;
  const size_t used_cells = static_cast<size_t>(num_st) * num_classes;
  for (size_t i = 0; i < used_cells; ++i)
    compact_table[i] = sc.table_buf[i];
  for (uint16_t i = 0; i < num_st; ++i)
    compact_match[i] = sc.match_buf[i];
  out.table = compact_table.take_unique();
  out.match_ops = compact_match.take_unique();
  out.num_states = num_st;
  out.num_classes = num_classes;
  return true;
}

LIBC_NOINLINE bool push_onepass_frame(BoundedVec<OnePassDfsFrame> &stk,
                                      uint32_t id, uint16_t rm, uint32_t tm,
                                      bool branched) {
  return stk.push({id, rm, tm, branched}, MAX_NFA_STATES * 2);
}

LIBC_NOINLINE bool try_compile_onepass(const SubmatchNFA &nfa,
                                       const SubmatchTree &tree,
                                       OnePassDFA &out) {
  const size_t nfa_n = nfa.states.len;
  if (nfa_n == 0 || nfa.start >= nfa_n || tree.num_groups() == 0 ||
      tree.num_groups() > ONE_PASS_MAX_GROUPS)
    return false;

  const uint16_t num_classes =
      compute_onepass_classes(nfa, tree, out.bytemap);
  const size_t max_states = cpp::min<size_t>(
      nfa_n, cpp::min<size_t>(ONE_PASS_MAX_STATES,
                              ONE_PASS_MAX_CELLS / num_classes));
  if (max_states < 2)
    return false;

  auto sc_ptr = make_unique<OnePassScratch>();
  if (!sc_ptr)
    return false;
  OnePassScratch &sc = *sc_ptr;
  if (!sc.init(nfa_n, max_states, num_classes))
    return false;

  auto get_or_add_state = [&](uint32_t nfa_id, uint16_t &num_st) -> uint16_t {
    if (nfa_id >= nfa_n)
      return ONE_PASS_DEAD;
    if (sc.nfa_to_op[nfa_id] != ONE_PASS_DEAD)
      return sc.nfa_to_op[nfa_id];
    if (num_st >= max_states)
      return ONE_PASS_DEAD;
    const uint16_t sid = num_st;
    ++num_st;
    sc.nfa_to_op[nfa_id] = sid;
    sc.entries[sid] = nfa_id;
    return sid;
  };

  uint16_t num_st = 0;
  if (get_or_add_state(nfa.start, num_st) == ONE_PASS_DEAD)
    return false;

  for (uint16_t s = 0; s < num_st; ++s) {
    for (size_t i = 0; i < nfa_n; ++i)
      sc.visited[i] = 0;
    sc.stk.clear();
    if (!push_onepass_frame(sc.stk, sc.entries[s], 0, 0, false))
      return false;

    while (!sc.stk.empty()) {
      const OnePassDfsFrame f = sc.stk.pop();
      if (f.id >= nfa_n)
        return false;
      if (sc.visited[f.id] != 0)
        return false; // Epsilon cycle or diamond ambiguity: not one-pass.
      sc.visited[f.id] = 1;

      const NfaState &st = nfa.states[f.id];
      switch (st.op) {
      case NfaOp::Dead:
        break;
      case NfaOp::Match:
        if (sc.match_buf[s].valid != 0)
          return false;
        sc.match_buf[s] = {f.reset_mask, 1, f.tag_mask};
        break;
      case NfaOp::Jump:
        if (!push_onepass_frame(sc.stk, st.out1, f.reset_mask, f.tag_mask,
                                f.branched))
          return false;
        break;
      case NfaOp::IterEnter:
      case NfaOp::IterExit:
        // Nullable-body repetition empty-iteration suppression requires dynamic
        // history tracking; fall back to run_submatch_nfa().
        return false;
      case NfaOp::Anchor:
        // Safe because extract_submatches() is only called on spans already
        // confirmed by the matcher: an unbranched start anchor or unconditional
        // match-suffix anchor must have been satisfied on every confirmed span.
        if (!((sc.entries[s] == nfa.start && !f.branched) ||
              is_unconditional_match_suffix(nfa, st.out1)))
          return false;
        if (!push_onepass_frame(sc.stk, st.out1, f.reset_mask, f.tag_mask,
                                f.branched))
          return false;
        break;
      case NfaOp::Split:
        if (!push_onepass_frame(sc.stk, st.out2, f.reset_mask, f.tag_mask,
                                true) ||
            !push_onepass_frame(sc.stk, st.out1, f.reset_mask, f.tag_mask,
                                true))
          return false;
        break;
      case NfaOp::TagOpen: {
        const uint16_t g = static_cast<uint16_t>(st.val & 0xFFFFu);
        const uint16_t g_last = static_cast<uint16_t>((st.val >> 16) & 0xFFFFu);
        uint16_t rm = f.reset_mask;
        uint32_t tm = f.tag_mask;
        if (g >= 1 && g <= ONE_PASS_MAX_GROUPS) {
          const uint32_t open_bit = 1u << ((g - 1) * 2);
          const uint32_t close_bit = 1u << ((g - 1) * 2 + 1);
          rm = static_cast<uint16_t>(rm | (1u << (g - 1)));
          tm = (tm & ~close_bit) | open_bit;
          for (uint16_t inner = static_cast<uint16_t>(g + 1);
               inner <= g_last && inner <= ONE_PASS_MAX_GROUPS; ++inner) {
            rm = static_cast<uint16_t>(rm | (1u << (inner - 1)));
            tm &= ~(3u << ((inner - 1) * 2));
          }
        }
        if (!push_onepass_frame(sc.stk, st.out1, rm, tm, f.branched))
          return false;
        break;
      }
      case NfaOp::TagClose: {
        const uint16_t g = static_cast<uint16_t>(st.val & 0xFFFFu);
        uint32_t tm = f.tag_mask;
        if (g >= 1 && g <= ONE_PASS_MAX_GROUPS)
          tm |= 1u << ((g - 1) * 2 + 1);
        if (!push_onepass_frame(sc.stk, st.out1, f.reset_mask, tm, f.branched))
          return false;
        break;
      }
      case NfaOp::ResetGroups: {
        const uint16_t lo = static_cast<uint16_t>(st.val & 0xFFFFu);
        const uint16_t hi = static_cast<uint16_t>((st.val >> 16) & 0xFFFFu);
        uint16_t rm = f.reset_mask;
        uint32_t tm = f.tag_mask;
        for (uint16_t g = lo; g <= hi && g <= ONE_PASS_MAX_GROUPS; ++g) {
          if (g >= 1) {
            rm = static_cast<uint16_t>(rm | (1u << (g - 1)));
            tm &= ~(3u << ((g - 1) * 2));
          }
        }
        if (!push_onepass_frame(sc.stk, st.out1, rm, tm, f.branched))
          return false;
        break;
      }
      case NfaOp::Literal:
      case NfaOp::ByteSet: {
        const uint16_t dst = get_or_add_state(st.out1, num_st);
        if (dst == ONE_PASS_DEAD)
          return false;
        if (!fill_onepass_consuming_row(st, tree, out.bytemap, num_classes, s,
                                        dst, f.reset_mask, f.tag_mask,
                                        sc.table_buf.get()))
          return false;
        break;
      }
      }
    }
  }

  return finalize_onepass_tables(sc, num_st, num_classes, out);
}

LIBC_INLINE void apply_onepass_ops(uint16_t reset_mask, uint32_t tag_mask,
                                   regoff_t pos, size_t tracked_groups,
                                   cpp::span<regmatch_t> pmatch) {
  if (LIBC_LIKELY(reset_mask == 0 && tag_mask == 0))
    return;
  uint16_t r = reset_mask;
  while (r != 0) {
    const size_t g = static_cast<size_t>(cpp::countr_zero(r)) + 1;
    if (g <= tracked_groups) {
      pmatch[g].rm_so = -1;
      pmatch[g].rm_eo = -1;
    }
    r = static_cast<uint16_t>(r & (r - 1));
  }
  uint32_t t = tag_mask;
  while (t != 0) {
    const unsigned bit = static_cast<unsigned>(cpp::countr_zero(t));
    const size_t g = static_cast<size_t>(bit >> 1) + 1;
    if (g <= tracked_groups) {
      if ((bit & 1u) == 0)
        pmatch[g].rm_so = pos;
      else
        pmatch[g].rm_eo = pos;
    }
    t &= (t - 1);
  }
}

LIBC_NOINLINE bool run_onepass(const OnePassDFA &op, const SubmatchTree &tree,
                               cpp::string_view input, MatchSpan span,
                               regoff_t base_offset,
                               cpp::span<regmatch_t> pmatch) {
  const size_t span_len = span.end - span.start;
  const size_t tracked_groups = cpp::min(pmatch.size() - 1, tree.num_groups());
  for (size_t g = 1; g <= tracked_groups; ++g) {
    pmatch[g].rm_so = -1;
    pmatch[g].rm_eo = -1;
  }
  uint16_t cur = 0;
  for (size_t i = 0; i < span_len; ++i) {
    const uint8_t c = static_cast<uint8_t>(input[span.start + i]);
    const OnePassCell cell =
        op.table[static_cast<size_t>(cur) * op.num_classes + op.bytemap[c]];
    if (LIBC_UNLIKELY(cell.next == ONE_PASS_DEAD))
      return false;
    apply_onepass_ops(cell.reset_mask, cell.tag_mask,
                      base_offset + static_cast<regoff_t>(span.start + i),
                      tracked_groups, pmatch);
    cur = cell.next;
  }
  const OnePassMatch m = op.match_ops[cur];
  if (LIBC_UNLIKELY(m.valid == 0))
    return false;
  apply_onepass_ops(m.reset_mask, m.tag_mask,
                    base_offset + static_cast<regoff_t>(span.end),
                    tracked_groups, pmatch);
  // Clear any partially opened group whose close tag was not reached.
  for (size_t g = 1; g <= tracked_groups; ++g) {
    if (pmatch[g].rm_so < 0 || pmatch[g].rm_eo < pmatch[g].rm_so) {
      pmatch[g].rm_so = -1;
      pmatch[g].rm_eo = -1;
    }
  }
  return true;
}

} // namespace

struct CachedSubmatchNFA {
  SubmatchNFA nfa;
  OnePassDFA onepass;
  bool has_onepass = false;
};

SubmatchTree::~SubmatchTree() { destroy_cached_submatch_nfa(cached_nfa); }

void SubmatchTree::set_cached_nfa(CachedSubmatchNFA *nfa) {
  if (cached_nfa != nfa)
    destroy_cached_submatch_nfa(cached_nfa);
  cached_nfa = nfa;
  nfa_cache_attempted = true;
}

CachedSubmatchNFA *compile_cached_submatch_nfa(const SubmatchTree &tree) {
  if (tree.num_groups() == 0 || tree.root() == INVALID_SUBMATCH_ID ||
      tree.get(tree.root()).fixed_len != VARIABLE_LEN)
    return nullptr;
  cpp::unique_ptr<uint16_t[]> ranks;
  if (!assign_preorder_ranks(tree, ranks))
    return nullptr;
  auto cached = make_unique<CachedSubmatchNFA>();
  if (!cached)
    return nullptr;
  if (!compile_submatch_nfa(tree, ranks.get(),
                            cpp::numeric_limits<size_t>::max(), cached->nfa))
    return nullptr;
  cached->has_onepass =
      try_compile_onepass(cached->nfa, tree, cached->onepass);
  return cached.release();
}

void destroy_cached_submatch_nfa(CachedSubmatchNFA *nfa) { delete nfa; }

MatchResult extract_submatches(const SubmatchTree &tree, cpp::string_view input,
                               MatchSpan span, regoff_t base_offset, int cflags,
                               int eflags, cpp::span<regmatch_t> pmatch,
                               const CachedSubmatchNFA *cached_nfa) {
  if (pmatch.size() <= 1 || tree.num_groups() == 0 ||
      tree.root() == INVALID_SUBMATCH_ID)
    return MatchResult::Match;

  // Fixed-offset fast path: O(groups) integer arithmetic, zero NFA simulation.
  if (tree.get(tree.root()).fixed_len != VARIABLE_LEN)
    return extract_fixed_submatches(tree, span, base_offset, pmatch);

  if (cached_nfa != nullptr) {
    if (cached_nfa->has_onepass &&
        run_onepass(cached_nfa->onepass, tree, input, span, base_offset,
                    pmatch))
      return MatchResult::Match;
    return run_submatch_nfa(cached_nfa->nfa, tree, input, span, base_offset,
                            cflags, eflags, pmatch);
  }

  cpp::unique_ptr<uint16_t[]> ranks;
  if (!assign_preorder_ranks(tree, ranks))
    return MatchResult::OutOfMemory;

  auto nfa = make_unique<SubmatchNFA>();
  if (!nfa)
    return MatchResult::OutOfMemory;
  if (!compile_submatch_nfa(tree, ranks.get(), span.end - span.start, *nfa))
    return MatchResult::OutOfMemory;
  ranks.reset();

  return run_submatch_nfa(*nfa, tree, input, span, base_offset, cflags, eflags,
                          pmatch);
}

} // namespace regex
} // namespace LIBC_NAMESPACE_DECL
