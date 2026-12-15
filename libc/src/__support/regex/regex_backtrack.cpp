//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
///
/// \file
/// Bounded-step leftmost-longest POSIX backreference matching implementation.
///
//===----------------------------------------------------------------------===//

#include "src/__support/regex/regex_backtrack.h"

#include "hdr/regex_macros.h"
#include "hdr/stdint_proxy.h"
#include "hdr/types/regmatch_t.h"
#include "hdr/types/regoff_t.h"
#include "hdr/types/size_t.h"
#include "src/__support/CPP/algorithm.h"
#include "src/__support/CPP/bit.h"
#include "src/__support/CPP/limits.h"
#include "src/__support/CPP/span.h"
#include "src/__support/CPP/string_view.h"
#include "src/__support/CPP/unique_ptr.h"
#include "src/__support/CPP/utility.h"
#include "src/__support/checked_ptr.h"
#include "src/__support/ctype_utils.h"
#include "src/__support/libc_assert.h"
#include "src/__support/macros/attributes.h"
#include "src/__support/macros/config.h"
#include "src/__support/math_extras.h"
#include "src/__support/regex/regex_ast.h"
#include "src/__support/regex/regex_submatch.h"

namespace LIBC_NAMESPACE_DECL {
namespace regex {

namespace {

constexpr uint32_t INVALID_PC = UINT32_MAX;
constexpr uint16_t INVALID_RANK = UINT16_MAX;
constexpr uint32_t MAX_BT_INSTS = 8192;
constexpr uint16_t MAX_BT_REPEATS = 1024;
constexpr size_t MAX_MEMO_BYTES = 32 * 1024;
constexpr size_t MAX_FRAME_BYTES = 1024 * 1024;
constexpr size_t MAX_EVENTS = 65536;
constexpr int32_t UNSET_POS = -1;

struct CaptureSpan {
  int32_t so = UNSET_POS;
  int32_t eo = UNSET_POS;
};

struct RepMeta {
  uint16_t min = 0;
  uint16_t max = 0;
  uint16_t g_first = 0;
  uint16_t g_last = 0;
  bool body_has_backref_group = false;
};

struct RepState {
  uint16_t count = 0;
  uint16_t pad = 0;
  uint32_t start_pos = INVALID_PC;
};

enum class BtEventKind : uint8_t {
  Open,
  Close,
  AltLeft,
  AltRight,
};

struct BtEvent {
  uint32_t pos = 0;
  uint16_t rank = 0;
  BtEventKind kind = BtEventKind::Open;
  uint8_t pad = 0;
  uint32_t seq = 0;
};

enum class BtOp : uint8_t {
  Match,
  Dead,
  Literal,
  ByteSet,
  Anchor,
  BackRef,
  Jump,
  Split,
  GroupOpen,
  GroupClose,
  TagEvent,
  ResetGroups,
  RepEnter,
  RepLoop,
};

struct BtInst {
  BtOp op = BtOp::Dead;
  uint8_t aux = 0;
  uint16_t memo_id = UINT16_MAX;
  uint16_t rank = INVALID_RANK;
  uint16_t extra = 0;
  uint32_t val = 0;
  uint32_t out1 = INVALID_PC;
  uint32_t out2 = INVALID_PC;
};

template <typename T> struct SmallBuf {
  cpp::unique_ptr<T[]> data;
  size_t len = 0;
  size_t cap = 0;

  SmallBuf() = default;
  SmallBuf(SmallBuf &&) = delete;
  SmallBuf &operator=(SmallBuf &&) = delete;

  LIBC_NOINLINE bool reserve(size_t need, size_t max_len) {
    if (need > max_len)
      return false;
    if (need <= cap)
      return true;
    size_t new_cap = cap == 0 ? 16 : cap;
    while (new_cap < need) {
      if (mul_overflow(new_cap, size_t(2), new_cap) || new_cap > max_len) {
        new_cap = max_len;
        break;
      }
    }
    auto next = make_unique_for_overwrite<T[]>(new_cap);
    if (!next)
      return false;
    for (size_t i = 0; i < len; ++i)
      next[i] = data[i];
    data = next.take_unique();
    cap = new_cap;
    return true;
  }

  bool push(const T &item, size_t max_len) {
    if (len >= max_len)
      return false;
    if (!reserve(len + 1, max_len))
      return false;
    data[len] = item;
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
  void swap(SmallBuf &other) {
    cpp::swap(data, other.data);
    cpp::swap(len, other.len);
    cpp::swap(cap, other.cap);
  }
  T &operator[](size_t i) {
    LIBC_ASSERT(i < len);
    return data[i];
  }
  const T &operator[](size_t i) const {
    LIBC_ASSERT(i < len);
    return data[i];
  }
};

struct BtProg {
  SmallBuf<BtInst> insts;
  SmallBuf<RepMeta> repeats;
  uint32_t start = INVALID_PC;
  uint16_t backref_mask = 0;
  uint16_t num_memo_pcs = 0;
  uint8_t bol_anchor_kind = ANCHOR_NONE;
  bool can_start_empty = true;
  ByteSet first_bytes{};

  bool add_inst(const BtInst &inst, uint32_t &out_pc) {
    if (insts.len >= MAX_BT_INSTS)
      return false;
    out_pc = static_cast<uint32_t>(insts.len);
    return insts.push(inst, MAX_BT_INSTS);
  }
};

struct PatchTarget {
  uint32_t pc = INVALID_PC;
  bool use_out2 = false;

  void apply(BtProg &prog, uint32_t target) const {
    if (pc == INVALID_PC)
      prog.start = target;
    else if (use_out2)
      prog.insts[pc].out2 = target;
    else
      prog.insts[pc].out1 = target;
  }
};

struct CompileTask {
  SubmatchId node_id;
  uint32_t next_pc;
  PatchTarget entry_patch;
  bool unsafe_loop;
};

// Assigns iterative pre-order AST ranks (parent < left child < right child)
// matching POSIX subexpression precedence.
LIBC_NOINLINE static bool
assign_preorder_ranks(const SubmatchTree &tree,
                      cpp::unique_ptr<uint16_t[]> &out_ranks) {
  const size_t n = tree.size();
  if (n == 0 || n >= INVALID_RANK)
    return false;
  auto ranks = make_unique_for_overwrite<uint16_t[]>(n);
  if (!ranks)
    return false;
  for (size_t i = 0; i < n; ++i)
    ranks[i] = INVALID_RANK;

  SmallBuf<SubmatchId> stack;
  if (!stack.push(tree.root(), SubmatchTree::MAX_NODES))
    return false;
  uint16_t next_rank = 0;
  while (!stack.empty()) {
    const SubmatchId id = stack.pop();
    ranks[id] = next_rank;
    ++next_rank;
    const SubmatchNode &node = tree.get(id);
    switch (node.kind) {
    case SubmatchKind::Concat:
    case SubmatchKind::Alt:
      if (!stack.push(node.b, SubmatchTree::MAX_NODES) ||
          !stack.push(node.a, SubmatchTree::MAX_NODES))
        return false;
      break;
    case SubmatchKind::Repeat:
    case SubmatchKind::Group:
      if (!stack.push(node.a, SubmatchTree::MAX_NODES))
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
  out_ranks = ranks.take_unique();
  return true;
}

// Returns ANCHOR_BUF_BOL / ANCHOR_BOL when every match of tree must begin
// with that start anchor, allowing scans to stop after start == 0.
static uint8_t leading_bol_anchor(const SubmatchTree &tree) {
  SubmatchId cur = tree.root();
  for (size_t steps = 0; steps < tree.size(); ++steps) {
    const SubmatchNode &n = tree.get(cur);
    switch (n.kind) {
    case SubmatchKind::Anchor:
      return static_cast<uint8_t>(n.a & (ANCHOR_BOL | ANCHOR_BUF_BOL));
    case SubmatchKind::Concat:
    case SubmatchKind::Group:
      cur = n.a;
      break;
    case SubmatchKind::Repeat:
      if (n.rep_min() == 0)
        return ANCHOR_NONE;
      cur = n.a;
      break;
    default:
      return ANCHOR_NONE;
    }
  }
  return ANCHOR_NONE;
}

LIBC_NOINLINE static bool emit_reset_inst(BtProg &prog, uint16_t g_first,
                                          uint16_t g_last, uint32_t next_pc,
                                          uint32_t &out_pc) {
  BtInst inst{};
  inst.op = BtOp::ResetGroups;
  inst.val =
      static_cast<uint32_t>(g_first) | (static_cast<uint32_t>(g_last) << 16);
  inst.out1 = next_pc;
  return prog.add_inst(inst, out_pc);
}

LIBC_NOINLINE static bool emit_tag_event(BtProg &prog, uint16_t rank,
                                         BtEventKind kind, uint32_t next_pc,
                                         uint32_t &out_pc) {
  BtInst inst{};
  inst.op = BtOp::TagEvent;
  inst.aux = static_cast<uint8_t>(kind);
  inst.rank = rank;
  inst.out1 = next_pc;
  return prog.add_inst(inst, out_pc);
}

// Computes exact backward reachability to any BtOp::BackRef instruction in
// O(ninsts) time using a CSR reverse adjacency list and BFS worklist.
LIBC_NOINLINE static bool
compute_reaches_backref(const BtProg &prog,
                        cpp::unique_ptr<uint8_t[]> &out_reaches) {
  const size_t ninsts = prog.insts.len;
  auto reaches = make_unique<uint8_t[]>(ninsts);
  if (!reaches)
    return false;
  auto rev_head = make_unique<uint32_t[]>(ninsts + 1);
  if (!rev_head)
    return false;

  for (size_t i = 0; i < ninsts; ++i) {
    const BtInst &inst = prog.insts[i];
    if (inst.out1 != INVALID_PC)
      ++rev_head[inst.out1 + 1];
    if (inst.out2 != INVALID_PC)
      ++rev_head[inst.out2 + 1];
  }
  for (size_t i = 0; i < ninsts; ++i)
    rev_head[i + 1] += rev_head[i];

  const size_t nedges = rev_head[ninsts];
  cpp::unique_ptr<uint32_t[]> rev_edges;
  if (nedges > 0) {
    auto edges = make_unique_for_overwrite<uint32_t[]>(nedges);
    if (!edges)
      return false;
    auto write_pos = make_unique_for_overwrite<uint32_t[]>(ninsts);
    if (!write_pos)
      return false;
    for (size_t i = 0; i < ninsts; ++i)
      write_pos[i] = rev_head[i];
    for (size_t i = 0; i < ninsts; ++i) {
      const BtInst &inst = prog.insts[i];
      if (inst.out1 != INVALID_PC) {
        const uint32_t idx = write_pos[inst.out1];
        write_pos[inst.out1] = idx + 1;
        edges[idx] = static_cast<uint32_t>(i);
      }
      if (inst.out2 != INVALID_PC) {
        const uint32_t idx = write_pos[inst.out2];
        write_pos[inst.out2] = idx + 1;
        edges[idx] = static_cast<uint32_t>(i);
      }
    }
    rev_edges = edges.take_unique();
  }

  SmallBuf<uint32_t> queue;
  for (size_t i = 0; i < ninsts; ++i) {
    if (prog.insts[i].op == BtOp::BackRef) {
      reaches[i] = 1;
      if (!queue.push(static_cast<uint32_t>(i), ninsts))
        return false;
    }
  }
  size_t qhead = 0;
  while (qhead < queue.len) {
    const uint32_t cur = queue[qhead];
    ++qhead;
    const uint32_t begin = rev_head[cur];
    const uint32_t end = rev_head[cur + 1];
    for (uint32_t e = begin; e < end; ++e) {
      const uint32_t pred = rev_edges[e];
      if (!reaches[pred]) {
        reaches[pred] = 1;
        if (!queue.push(pred, ninsts))
          return false;
      }
    }
  }
  out_reaches = reaches.take_unique();
  return true;
}

// Iteratively compiles SubmatchTree into a bounded bytecode program with
// paired POSIX precedence tags and O(N) backward BackRef reachability.
LIBC_NOINLINE static void compute_first_bytes(const SubmatchTree &tree,
                                              ByteSet &out_first,
                                              bool &out_can_start_empty) {
  out_first.reset();
  const SubmatchId root = tree.root();
  if (root == INVALID_SUBMATCH_ID) {
    out_can_start_empty = false;
    return;
  }
  out_can_start_empty = tree.get(root).can_match_empty();
  if (out_can_start_empty)
    return;
  SmallBuf<SubmatchId> stack;
  if (!stack.push(root, SubmatchTree::MAX_NODES)) {
    out_can_start_empty = true;
    return;
  }
  while (!stack.empty()) {
    const SubmatchNode &node = tree.get(stack.pop());
    switch (node.kind) {
    case SubmatchKind::EmptySet:
    case SubmatchKind::EmptyStr:
    case SubmatchKind::Anchor:
      break;
    case SubmatchKind::BackRef:
      // Conservatively allow any byte if a backreference is reachable at start.
      out_can_start_empty = true;
      return;
    case SubmatchKind::Literal:
      out_first.set(node.lit_lo());
      out_first.set(node.lit_hi());
      break;
    case SubmatchKind::ByteSet: {
      const ByteSet &bs = tree.get_byte_set(node.a);
      for (size_t b = 0; b < BYTE_SET_BITS; ++b)
        if (bs.test(b))
          out_first.set(b);
      break;
    }
    case SubmatchKind::Group:
      if (!stack.push(node.a, SubmatchTree::MAX_NODES)) {
        out_can_start_empty = true;
        return;
      }
      break;
    case SubmatchKind::Alt:
      if (!stack.push(node.a, SubmatchTree::MAX_NODES) ||
          !stack.push(node.b, SubmatchTree::MAX_NODES)) {
        out_can_start_empty = true;
        return;
      }
      break;
    case SubmatchKind::Concat:
      if (!stack.push(node.a, SubmatchTree::MAX_NODES)) {
        out_can_start_empty = true;
        return;
      }
      if (tree.get(node.a).can_match_empty() &&
          !stack.push(node.b, SubmatchTree::MAX_NODES)) {
        out_can_start_empty = true;
        return;
      }
      break;
    case SubmatchKind::Repeat:
      if (node.rep_max() > 0 && !stack.push(node.a, SubmatchTree::MAX_NODES)) {
        out_can_start_empty = true;
        return;
      }
      break;
    }
  }
}

LIBC_NOINLINE static bool
compile_backtrack_repeat(const SubmatchTree &tree, const uint16_t *ranks,
                         bool track_events, BtProg &prog,
                         SmallBuf<CompileTask> &work, const CompileTask &task,
                         const SubmatchNode &node, uint16_t rank) {
  const uint16_t min_rep = node.rep_min();
  const uint16_t max_rep = node.rep_max();
  const SubmatchNode &body = tree.get(node.a);

  if (prog.repeats.len >= MAX_BT_REPEATS)
    return false;
  const uint16_t rep_id = static_cast<uint16_t>(prog.repeats.len);
  RepMeta meta{};
  meta.min = min_rep;
  meta.max = max_rep;
  meta.g_first = body.group_first;
  meta.g_last = body.group_last;
  if (!prog.repeats.push(meta, MAX_BT_REPEATS))
    return false;

  // Wrap the whole Repeat with paired Open/Close tags when subgroup
  // disambiguation is active so whole-repetition span maximizes before
  // inner/following subexpressions (e.g. (a|aa)+\1).
  uint32_t rep_exit = task.next_pc;
  if (track_events &&
      !emit_tag_event(prog, rank, BtEventKind::Close, task.next_pc, rep_exit))
    return false;

  BtInst loop_inst{};
  loop_inst.op = BtOp::RepLoop;
  loop_inst.val = rep_id;
  loop_inst.out2 = rep_exit;
  uint32_t loop_pc = INVALID_PC;
  if (!prog.add_inst(loop_inst, loop_pc))
    return false;

  uint32_t outer_open_pc = loop_pc;
  if (track_events &&
      !emit_tag_event(prog, rank, BtEventKind::Open, loop_pc, outer_open_pc))
    return false;

  BtInst enter_inst{};
  enter_inst.op = BtOp::RepEnter;
  enter_inst.val = rep_id;
  enter_inst.aux = task.unsafe_loop ? 0 : 1; // Memoisation candidate.
  enter_inst.out1 = outer_open_pc;
  uint32_t enter_pc = INVALID_PC;
  if (!prog.add_inst(enter_inst, enter_pc))
    return false;
  task.entry_patch.apply(prog, enter_pc);

  // Emit paired per-iteration Open/Close tags on ungrouped variable-length
  // Repeat bodies so earlier iterations maximize before later iterations.
  // Positive fixed-length bodies (e.g., '.', '[a-z]', 'ab') have a unique
  // iteration partition once the outer Repeat span is fixed.
  const bool need_body_tags =
      track_events && body.kind != SubmatchKind::Group &&
      body.kind != SubmatchKind::Repeat &&
      body.kind != SubmatchKind::EmptyStr &&
      (body.fixed_len == VARIABLE_LEN || body.fixed_len == 0);
  uint32_t body_next = loop_pc;
  PatchTarget body_patch{loop_pc, false};
  if (need_body_tags) {
    if (!emit_tag_event(prog, ranks[node.a], BtEventKind::Close, loop_pc,
                        body_next))
      return false;
    uint32_t body_open = INVALID_PC;
    if (!emit_tag_event(prog, ranks[node.a], BtEventKind::Open, INVALID_PC,
                        body_open))
      return false;
    body_patch.apply(prog, body_open);
    body_patch = {body_open, false};
  }

  const bool body_unsafe = task.unsafe_loop || min_rep > 1 ||
                           max_rep != REPEAT_INF || body.can_match_empty();
  return work.push({node.a, body_next, body_patch, body_unsafe},
                   MAX_BT_INSTS * 2);
}

LIBC_NOINLINE static bool compile_backtrack_prog(const SubmatchTree &tree,
                                                 BtProg &prog,
                                                 bool track_events) {
  if (tree.size() == 0 || tree.size() >= INVALID_RANK)
    return false;
  cpp::unique_ptr<uint16_t[]> ranks;
  if (track_events && !assign_preorder_ranks(tree, ranks))
    return false;
  prog.bol_anchor_kind = leading_bol_anchor(tree);
  compute_first_bytes(tree, prog.first_bytes, prog.can_start_empty);

  BtInst match_inst{};
  match_inst.op = BtOp::Match;
  uint32_t match_pc = INVALID_PC;
  if (!prog.add_inst(match_inst, match_pc))
    return false;

  SmallBuf<CompileTask> work;
  if (!work.push({tree.root(), match_pc, {INVALID_PC, false}, false},
                 MAX_BT_INSTS * 2))
    return false;

  while (!work.empty()) {
    CompileTask task = work.pop();
    const SubmatchNode &node = tree.get(task.node_id);
    const uint16_t rank =
        track_events ? ranks[task.node_id] : static_cast<uint16_t>(0);
    switch (node.kind) {
    case SubmatchKind::EmptySet: {
      BtInst inst{};
      inst.op = BtOp::Dead;
      uint32_t pc = INVALID_PC;
      if (!prog.add_inst(inst, pc))
        return false;
      task.entry_patch.apply(prog, pc);
      break;
    }
    case SubmatchKind::EmptyStr:
      task.entry_patch.apply(prog, task.next_pc);
      break;
    case SubmatchKind::Literal: {
      BtInst inst{};
      inst.op = BtOp::Literal;
      inst.val = node.lit_lo();
      inst.aux = node.lit_hi();
      inst.out1 = task.next_pc;
      uint32_t pc = INVALID_PC;
      if (!prog.add_inst(inst, pc))
        return false;
      task.entry_patch.apply(prog, pc);
      break;
    }
    case SubmatchKind::ByteSet: {
      BtInst inst{};
      inst.op = BtOp::ByteSet;
      inst.val = node.a;
      inst.out1 = task.next_pc;
      uint32_t pc = INVALID_PC;
      if (!prog.add_inst(inst, pc))
        return false;
      task.entry_patch.apply(prog, pc);
      break;
    }
    case SubmatchKind::Anchor: {
      BtInst inst{};
      inst.op = BtOp::Anchor;
      inst.aux = static_cast<uint8_t>(node.a);
      inst.out1 = task.next_pc;
      uint32_t pc = INVALID_PC;
      if (!prog.add_inst(inst, pc))
        return false;
      task.entry_patch.apply(prog, pc);
      break;
    }
    case SubmatchKind::BackRef: {
      BtInst inst{};
      inst.op = BtOp::BackRef;
      inst.val = node.a;
      inst.out1 = task.next_pc;
      uint32_t pc = INVALID_PC;
      if (!prog.add_inst(inst, pc))
        return false;
      if (node.a >= 1 && node.a <= MAX_BACKREFS)
        prog.backref_mask |= static_cast<uint16_t>(1u << node.a);
      task.entry_patch.apply(prog, pc);
      break;
    }
    case SubmatchKind::Concat: {
      const SubmatchNode &l = tree.get(node.a);
      const bool need_left_tags =
          track_events && l.kind != SubmatchKind::Group &&
          l.kind != SubmatchKind::Repeat && l.kind != SubmatchKind::EmptyStr;
      uint32_t right_entry = INVALID_PC;
      if (need_left_tags) {
        if (!emit_tag_event(prog, ranks[node.a], BtEventKind::Close, INVALID_PC,
                            right_entry))
          return false;
      } else {
        BtInst join{};
        join.op = BtOp::Jump;
        if (!prog.add_inst(join, right_entry))
          return false;
      }
      PatchTarget left_patch = task.entry_patch;
      if (need_left_tags) {
        uint32_t open_pc = INVALID_PC;
        if (!emit_tag_event(prog, ranks[node.a], BtEventKind::Open, INVALID_PC,
                            open_pc))
          return false;
        left_patch.apply(prog, open_pc);
        left_patch = {open_pc, false};
      }
      if (!work.push(
              {node.b, task.next_pc, {right_entry, false}, task.unsafe_loop},
              MAX_BT_INSTS * 2) ||
          !work.push({node.a, right_entry, left_patch, task.unsafe_loop},
                     MAX_BT_INSTS * 2))
        return false;
      break;
    }
    case SubmatchKind::Alt: {
      BtInst sp{};
      sp.op = BtOp::Split;
      sp.aux = task.unsafe_loop ? 0 : 1; // Memoisation candidate.
      sp.rank = rank;
      uint32_t sp_pc = INVALID_PC;
      if (!prog.add_inst(sp, sp_pc))
        return false;
      task.entry_patch.apply(prog, sp_pc);

      const SubmatchNode &l = tree.get(node.a);
      const SubmatchNode &r = tree.get(node.b);
      PatchTarget left_patch{sp_pc, false};
      PatchTarget right_patch{sp_pc, true};
      if (track_events) {
        uint32_t ev_l = INVALID_PC;
        uint32_t ev_r = INVALID_PC;
        if (!emit_tag_event(prog, rank, BtEventKind::AltLeft, INVALID_PC,
                            ev_l) ||
            !emit_tag_event(prog, rank, BtEventKind::AltRight, INVALID_PC,
                            ev_r))
          return false;
        left_patch.apply(prog, ev_l);
        left_patch = {ev_l, false};
        right_patch.apply(prog, ev_r);
        right_patch = {ev_r, false};
      }
      if (r.has_groups()) {
        uint32_t rst = INVALID_PC;
        if (!emit_reset_inst(prog, r.group_first, r.group_last, INVALID_PC,
                             rst))
          return false;
        left_patch.apply(prog, rst);
        left_patch = {rst, false};
      }
      if (l.has_groups()) {
        uint32_t rst = INVALID_PC;
        if (!emit_reset_inst(prog, l.group_first, l.group_last, INVALID_PC,
                             rst))
          return false;
        right_patch.apply(prog, rst);
        right_patch = {rst, false};
      }
      if (!work.push({node.b, task.next_pc, right_patch, task.unsafe_loop},
                     MAX_BT_INSTS * 2) ||
          !work.push({node.a, task.next_pc, left_patch, task.unsafe_loop},
                     MAX_BT_INSTS * 2))
        return false;
      break;
    }
    case SubmatchKind::Group: {
      const uint16_t gid = static_cast<uint16_t>(node.b);
      BtInst close_inst{};
      close_inst.op = BtOp::GroupClose;
      close_inst.rank = rank;
      close_inst.val = gid;
      close_inst.out1 = task.next_pc;
      uint32_t close_pc = INVALID_PC;
      if (!prog.add_inst(close_inst, close_pc))
        return false;

      BtInst open_inst{};
      open_inst.op = BtOp::GroupOpen;
      open_inst.rank = rank;
      open_inst.val = static_cast<uint32_t>(gid) |
                      (static_cast<uint32_t>(node.group_last) << 16);
      uint32_t open_pc = INVALID_PC;
      if (!prog.add_inst(open_inst, open_pc))
        return false;
      task.entry_patch.apply(prog, open_pc);

      if (!work.push({node.a, close_pc, {open_pc, false}, task.unsafe_loop},
                     MAX_BT_INSTS * 2))
        return false;
      break;
    }
    case SubmatchKind::Repeat:
      if (!compile_backtrack_repeat(tree, ranks.get(), track_events, prog, work,
                                    task, node, rank))
        return false;
      break;
    }
  }

  if (prog.start == INVALID_PC)
    return false;

  // Populate body_has_backref_group now that backref_mask is complete.
  for (size_t i = 0; i < prog.repeats.len; ++i) {
    RepMeta &m = prog.repeats[i];
    if (m.g_first > 0) {
      const uint16_t lim =
          cpp::min(m.g_last, static_cast<uint16_t>(MAX_BACKREFS));
      for (uint16_t g = m.g_first; g <= lim; ++g) {
        if ((prog.backref_mask & static_cast<uint16_t>(1u << g)) != 0) {
          m.body_has_backref_group = true;
          break;
        }
      }
    }
  }

  cpp::unique_ptr<uint8_t[]> reaches_br;
  if (!compute_reaches_backref(prog, reaches_br))
    return false;

  uint16_t next_memo_id = 0;
  for (size_t i = 0; i < prog.insts.len; ++i) {
    BtInst &inst = prog.insts[i];
    if ((inst.op == BtOp::Split || inst.op == BtOp::RepEnter) &&
        inst.aux != 0 && !reaches_br[i] && next_memo_id < UINT16_MAX) {
      inst.memo_id = next_memo_id;
      ++next_memo_id;
    }
  }
  prog.num_memo_pcs = next_memo_id;
  return true;
}

static bool event_less(const BtEvent &a, const BtEvent &b) {
  const bool a_alt =
      a.kind == BtEventKind::AltLeft || a.kind == BtEventKind::AltRight;
  const bool b_alt =
      b.kind == BtEventKind::AltLeft || b.kind == BtEventKind::AltRight;
  if (a_alt != b_alt)
    return !a_alt;
  if (a.rank != b.rank)
    return a.rank < b.rank;
  return a.seq < b.seq;
}

static void sort_events(SmallBuf<BtEvent> &v) {
  const size_t n = v.len;
  if (n < 2)
    return;
  auto sift_down = [&](size_t start, size_t end) {
    size_t root = start;
    while (root * 2 + 1 < end) {
      size_t child = root * 2 + 1;
      size_t swap_idx = root;
      if (event_less(v[swap_idx], v[child]))
        swap_idx = child;
      if (child + 1 < end && event_less(v[swap_idx], v[child + 1]))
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

// Estimates O(n log n) heapsort work in step-budget units so repeated event
// trace comparisons stay bounded by step_limit.
static constexpr size_t event_sort_steps(size_t n) {
  if (n < 2)
    return 1;
  const uint32_t lg =
      32u - static_cast<uint32_t>(cpp::countl_zero(static_cast<uint32_t>(n)));
  return n * static_cast<size_t>(lg);
}

// Compares two already-sorted match event traces (s1 = cand vs s2 = best) at
// identical start and end offsets using POSIX / Okui-Suzuki pre-order AST rank
// priority.  Returns < 0 if cand has strictly higher POSIX priority than best.
static int compare_sorted_event_traces(const SmallBuf<BtEvent> &s1,
                                       const SmallBuf<BtEvent> &s2) {
  size_t i1 = 0;
  size_t i2 = 0;
  while (i1 < s1.len || i2 < s2.len) {
    const bool has1 = i1 < s1.len;
    const bool has2 = i2 < s2.len;
    const bool alt1 = has1 && (s1[i1].kind == BtEventKind::AltLeft ||
                               s1[i1].kind == BtEventKind::AltRight);
    const bool alt2 = has2 && (s2[i2].kind == BtEventKind::AltLeft ||
                               s2[i2].kind == BtEventKind::AltRight);
    bool cur_alt = false;
    uint16_t cur_rank = INVALID_RANK;
    if (has1 && has2) {
      if (alt1 != alt2) {
        cur_alt = !alt1 ? alt1 : alt2;
        cur_rank = !alt1 ? s1[i1].rank : s2[i2].rank;
      } else {
        cur_alt = alt1;
        cur_rank = cpp::min(s1[i1].rank, s2[i2].rank);
      }
    } else if (has1) {
      cur_alt = alt1;
      cur_rank = s1[i1].rank;
    } else {
      cur_alt = alt2;
      cur_rank = s2[i2].rank;
    }

    auto in_key = [&](const SmallBuf<BtEvent> &seq, size_t idx) {
      if (idx >= seq.len)
        return false;
      const bool is_alt = seq[idx].kind == BtEventKind::AltLeft ||
                          seq[idx].kind == BtEventKind::AltRight;
      return is_alt == cur_alt && seq[idx].rank == cur_rank;
    };

    while (true) {
      const bool h1 = in_key(s1, i1);
      const bool h2 = in_key(s2, i2);
      if (!h1 && !h2)
        break;
      if (!cur_alt) {
        if (h1 && h2) {
          const BtEvent &e1 = s1[i1];
          const BtEvent &e2 = s2[i2];
          if (e1.kind == e2.kind && e1.pos == e2.pos) {
            ++i1;
            ++i2;
            continue;
          }
          if (e1.kind == BtEventKind::Close && e2.kind == BtEventKind::Close)
            return (e1.pos > e2.pos) ? -1 : 1;
          if (e1.kind == BtEventKind::Open && e2.kind == BtEventKind::Open)
            return (e1.pos < e2.pos) ? -1 : 1;
          return (e1.kind == BtEventKind::Close) ? 1 : -1;
        }
        const BtEvent &e = h1 ? s1[i1] : s2[i2];
        if (e.kind == BtEventKind::Close)
          return h1 ? 1 : -1;
        return h1 ? -1 : 1;
      }
      if (h1 && h2) {
        if (s1[i1].kind == s2[i2].kind) {
          ++i1;
          ++i2;
          continue;
        }
        return (s1[i1].kind == BtEventKind::AltLeft) ? -1 : 1;
      }
      return h1 ? -1 : 1;
    }
  }
  return 0;
}

enum class FrameKind : uint8_t {
  Exec,
  RestoreCap,
  RestoreRep,
  PopEvent,
  PostMemo,
};

struct BacktrackFrame {
  FrameKind kind = FrameKind::Exec;
  uint8_t aux = 0;
  uint16_t idx = 0;
  uint32_t a = 0;
  uint32_t b = 0;
  uint32_t c = 0;
};
static_assert(sizeof(BacktrackFrame) == 16,
              "BacktrackFrame must stay compact");

constexpr size_t MAX_FRAMES = MAX_FRAME_BYTES / sizeof(BacktrackFrame);

// Encapsulated caller-local backtracking state keeping stack frames tiny and
// memory strictly bounded (frames lazily grown up to 1 MiB, visited_words <=
// 32 KiB).
struct BacktrackState {
  BtProg prog;
  cpp::unique_ptr<BacktrackFrame[]> frames;
  size_t frame_len = 0;
  size_t frame_cap = 0;
  cpp::unique_ptr<uint64_t[]> visited_words;
  size_t memo_stride = 0;
  cpp::unique_ptr<CaptureSpan[]> caps;
  cpp::unique_ptr<CaptureSpan[]> best_caps;
  cpp::unique_ptr<RepState[]> rep_states;
  SmallBuf<BtEvent> curr_events;
  SmallBuf<BtEvent> best_events;
  SmallBuf<BtEvent> cmp_s1;
  size_t num_groups = 0;
  size_t steps = 0;
  size_t step_limit = LIBC_CONF_REGEX_BACKTRACK_LIMIT;
  uint32_t match_epoch = 0;
  bool want_match_only = false;
  bool track_events = false;
  bool best_events_sorted = false;
  bool has_best = false;
  uint32_t best_end = 0;

  BacktrackState() = default;
  BacktrackState(BacktrackState &&) = delete;
  BacktrackState &operator=(BacktrackState &&) = delete;

  bool init(const SubmatchTree &tree, size_t input_len, bool match_only,
            bool with_events) {
    want_match_only = match_only;
    track_events = with_events;
    if (!compile_backtrack_prog(tree, prog, track_events))
      return false;
    const size_t base_limit =
        static_cast<size_t>(LIBC_CONF_REGEX_BACKTRACK_LIMIT);
    const size_t max_linear_bonus = base_limit * 16;
    const size_t linear_bonus = (input_len >= max_linear_bonus / 16)
                                    ? max_linear_bonus
                                    : (input_len * 16);
    step_limit = base_limit + linear_bonus;
    num_groups = tree.num_groups();
    {
      auto c = make_unique<CaptureSpan[]>(num_groups + 1);
      if (!c)
        return false;
      caps = c.take_unique();
    }
    if (track_events) {
      auto bc = make_unique<CaptureSpan[]>(num_groups + 1);
      if (!bc)
        return false;
      best_caps = bc.take_unique();
    }
    if (prog.repeats.len > 0) {
      auto rs = make_unique<RepState[]>(prog.repeats.len);
      if (!rs)
        return false;
      rep_states = rs.take_unique();
    }

    if (prog.num_memo_pcs > 0 && input_len < SIZE_MAX) {
      const size_t stride = input_len + 1;
      size_t total_bits = 0;
      if (!mul_overflow(static_cast<size_t>(prog.num_memo_pcs), stride,
                        total_bits)) {
        const size_t num_words =
            total_bits / 64 + static_cast<size_t>((total_bits % 64) != 0);
        size_t total_bytes = 0;
        if (num_words > 0 &&
            !mul_overflow(num_words, sizeof(uint64_t), total_bytes) &&
            total_bytes <= MAX_MEMO_BYTES) {
          auto vw = make_unique<uint64_t[]>(num_words);
          if (vw) {
            visited_words = vw.take_unique();
            memo_stride = stride;
          }
        }
      }
    }
    return true;
  }

  void reset_for_start() {
    frame_len = 0;
    best_events_sorted = false;
    has_best = false;
    best_end = 0;
    curr_events.clear();
    best_events.clear();
    for (size_t g = 0; g <= num_groups; ++g) {
      caps[g] = {UNSET_POS, UNSET_POS};
      if (best_caps)
        best_caps[g] = {UNSET_POS, UNSET_POS};
    }
    for (size_t r = 0; r < prog.repeats.len; ++r)
      rep_states[r] = RepState{};
  }

  bool consume_steps(size_t n) {
    if (n > step_limit - steps) {
      steps = step_limit;
      return false;
    }
    steps += n;
    return true;
  }

  bool consume_step() { return consume_steps(1); }

  bool push_frame(const BacktrackFrame &frame) {
    if (frame_len >= MAX_FRAMES)
      return false;
    if (frame_len == frame_cap) {
      size_t new_cap = frame_cap == 0 ? 64 : frame_cap;
      if (frame_cap > 0) {
        if (mul_overflow(new_cap, size_t(2), new_cap) || new_cap > MAX_FRAMES)
          new_cap = MAX_FRAMES;
      } else if (new_cap > MAX_FRAMES) {
        new_cap = MAX_FRAMES;
      }
      auto next = make_unique_for_overwrite<BacktrackFrame[]>(new_cap);
      if (!next)
        return false;
      for (size_t i = 0; i < frame_len; ++i)
        next[i] = frames[i];
      frames = next.take_unique();
      frame_cap = new_cap;
    }
    frames[frame_len] = frame;
    ++frame_len;
    return true;
  }

  BacktrackFrame pop_frame() {
    LIBC_ASSERT(frame_len > 0);
    --frame_len;
    return frames[frame_len];
  }

  bool push_exec(uint32_t pc, uint32_t pos) {
    return push_frame({FrameKind::Exec, 0, 0, pc, pos, 0});
  }

  bool push_event(uint32_t pos, uint16_t rank, BtEventKind kind) {
    if (!curr_events.push({pos, rank, kind, 0, 0}, MAX_EVENTS))
      return false;
    if (!push_frame({FrameKind::PopEvent, 0, 0, 0, 0, 0})) {
      curr_events.pop();
      return false;
    }
    return true;
  }

  bool push_restore_cap(uint16_t gid, CaptureSpan old_cap) {
    return push_frame({FrameKind::RestoreCap, 0, gid,
                       cpp::bit_cast<uint32_t>(old_cap.so),
                       cpp::bit_cast<uint32_t>(old_cap.eo), 0});
  }

  bool push_restore_rep(uint16_t rep_id, RepState old_st) {
    return push_frame({FrameKind::RestoreRep, 0, rep_id, old_st.count,
                       old_st.start_pos, 0});
  }

  bool is_memo_failed(uint16_t memo_id, uint32_t pos) const {
    if (!visited_words || memo_id == UINT16_MAX)
      return false;
    const size_t bit =
        static_cast<size_t>(memo_id) * memo_stride + static_cast<size_t>(pos);
    return (visited_words[bit / 64] & (uint64_t(1) << (bit % 64))) != 0;
  }

  void mark_memo_failed(uint16_t memo_id, uint32_t pos) {
    if (!visited_words || memo_id == UINT16_MAX)
      return;
    const size_t bit =
        static_cast<size_t>(memo_id) * memo_stride + static_cast<size_t>(pos);
    visited_words[bit / 64] |= (uint64_t(1) << (bit % 64));
  }

  bool record_match(uint32_t end_pos) {
    if (match_epoch < UINT32_MAX)
      ++match_epoch;
    if (!track_events) {
      if (!has_best || end_pos > best_end) {
        has_best = true;
        best_end = end_pos;
      }
      return true;
    }
    if (!has_best || end_pos > best_end) {
      if (!consume_steps(curr_events.len >> 2))
        return false;
      if (!best_events.reserve(curr_events.len, MAX_EVENTS))
        return false;
      best_events.len = curr_events.len;
      for (size_t i = 0; i < curr_events.len; ++i) {
        BtEvent ev = curr_events[i];
        ev.seq = static_cast<uint32_t>(i);
        best_events[i] = ev;
      }
      best_events_sorted = false;
      has_best = true;
      best_end = end_pos;
      for (size_t g = 1; g <= num_groups; ++g)
        best_caps[g] = caps[g];
      return true;
    }
    if (end_pos < best_end)
      return true;

    if (!best_events_sorted) {
      if (!consume_steps(event_sort_steps(best_events.len)))
        return false;
      sort_events(best_events);
      best_events_sorted = true;
    }
    const size_t tie_steps = event_sort_steps(curr_events.len) +
                             ((curr_events.len + best_events.len) >> 1);
    if (!consume_steps(tie_steps))
      return false;
    cmp_s1.clear();
    if (!cmp_s1.reserve(curr_events.len, MAX_EVENTS))
      return false;
    cmp_s1.len = curr_events.len;
    for (size_t i = 0; i < curr_events.len; ++i) {
      BtEvent ev = curr_events[i];
      ev.seq = static_cast<uint32_t>(i);
      cmp_s1[i] = ev;
    }
    sort_events(cmp_s1);
    if (compare_sorted_event_traces(cmp_s1, best_events) < 0) {
      best_events.swap(cmp_s1);
      best_events_sorted = true;
      for (size_t g = 1; g <= num_groups; ++g)
        best_caps[g] = caps[g];
    }
    return true;
  }
};

static constexpr bool bytes_match(uint8_t a, uint8_t b, bool icase) {
  if (a == b)
    return true;
  if (!icase)
    return false;
  return internal::tolower(static_cast<char>(a)) ==
         internal::tolower(static_cast<char>(b));
}

} // namespace

MatchResult match_backtrack(const SubmatchTree &tree, cpp::string_view input,
                            regoff_t base_offset, int cflags, int eflags,
                            cpp::span<regmatch_t> pmatch) {
  if (tree.root() == INVALID_SUBMATCH_ID)
    return MatchResult::NoMatch;
  if (input.size() >= static_cast<size_t>(cpp::numeric_limits<int32_t>::max()))
    return MatchResult::OutOfMemory;

  const bool want_match_only = pmatch.empty();
  const bool want_subgroups = pmatch.size() > 1 && tree.num_groups() > 0;
  auto state_ptr = make_unique<BacktrackState>();
  if (!state_ptr)
    return MatchResult::OutOfMemory;
  BacktrackState &st = *state_ptr;
  if (!st.init(tree, input.size(), want_match_only, want_subgroups))
    return MatchResult::OutOfMemory;

  const bool icase = (cflags & REG_ICASE) != 0;
  const uint32_t input_len = static_cast<uint32_t>(input.size());
  const bool only_start_zero =
      ((st.prog.bol_anchor_kind & ANCHOR_BUF_BOL) != 0) ||
      (((st.prog.bol_anchor_kind & ANCHOR_BOL) != 0) &&
       !(cflags & REG_NEWLINE));
  const uint32_t max_start = only_start_zero ? 0 : input_len;

  // POSIX leftmost-longest: scan start positions S in ascending order and stop
  // at the first S that yields any match, maximizing E and submatches from S.
  for (uint32_t start = 0; start <= max_start; ++start) {
    if (!st.prog.can_start_empty &&
        (start >= input_len ||
         !st.prog.first_bytes.test(static_cast<uint8_t>(input[start]))))
      continue;
    st.reset_for_start();
    if (!st.push_exec(st.prog.start, start))
      return MatchResult::OutOfMemory;

    while (st.frame_len > 0) {
      BacktrackFrame frame = st.pop_frame();
      switch (frame.kind) {
      case FrameKind::RestoreCap:
        st.caps[frame.idx] = {cpp::bit_cast<int32_t>(frame.a),
                              cpp::bit_cast<int32_t>(frame.b)};
        continue;
      case FrameKind::RestoreRep:
        st.rep_states[frame.idx] = {static_cast<uint16_t>(frame.a), 0, frame.b};
        continue;
      case FrameKind::PopEvent:
        st.curr_events.pop();
        continue;
      case FrameKind::PostMemo:
        if (st.match_epoch == frame.c)
          st.mark_memo_failed(frame.idx, frame.b);
        continue;
      case FrameKind::Exec:
        break;
      }

      if (!st.consume_step())
        return MatchResult::OutOfMemory;

      const uint32_t pc = frame.a;
      const uint32_t pos = frame.b;
      const BtInst &inst = st.prog.insts[pc];

      if (inst.memo_id != UINT16_MAX && st.match_epoch < UINT32_MAX) {
        if (st.is_memo_failed(inst.memo_id, pos))
          continue;
        if (!st.push_frame({FrameKind::PostMemo, 0, inst.memo_id, pc, pos,
                            st.match_epoch}))
          return MatchResult::OutOfMemory;
      }

      switch (inst.op) {
      case BtOp::Dead:
        break;
      case BtOp::Match:
        if (st.want_match_only)
          return MatchResult::Match;
        if (!st.record_match(pos))
          return MatchResult::OutOfMemory;
        if (!st.track_events && st.best_end == input_len)
          st.frame_len = 0;
        break;
      case BtOp::Literal:
        if (pos < input_len) {
          const uint8_t c = static_cast<uint8_t>(input[pos]);
          if (c == static_cast<uint8_t>(inst.val) || c == inst.aux) {
            if (!st.push_exec(inst.out1, pos + 1))
              return MatchResult::OutOfMemory;
          }
        }
        break;
      case BtOp::ByteSet:
        if (pos < input_len) {
          const uint8_t c = static_cast<uint8_t>(input[pos]);
          if (tree.get_byte_set(inst.val).test(c)) {
            if (!st.push_exec(inst.out1, pos + 1))
              return MatchResult::OutOfMemory;
          }
        }
        break;
      case BtOp::Anchor: {
        const uint8_t ctx = anchor_ctx_at(input, pos, cflags, eflags);
        if ((ctx & inst.aux) == inst.aux) {
          if (!st.push_exec(inst.out1, pos))
            return MatchResult::OutOfMemory;
        }
        break;
      }
      case BtOp::BackRef: {
        const uint32_t gid = inst.val;
        if (gid == 0 || gid > st.num_groups)
          break;
        const CaptureSpan cap = st.caps[gid];
        if (cap.so < 0 || cap.eo < cap.so)
          break;
        const uint32_t len = static_cast<uint32_t>(cap.eo - cap.so);
        if (len > input_len - pos)
          break;
        bool ok = true;
        uint32_t i = 0;
        while (i < len) {
          const uint32_t chunk = cpp::min(len - i, 64u);
          uint32_t compared = chunk;
          for (uint32_t j = 0; j < chunk; ++j) {
            const uint8_t a = static_cast<uint8_t>(
                input[static_cast<uint32_t>(cap.so) + i + j]);
            const uint8_t b = static_cast<uint8_t>(input[pos + i + j]);
            if (!bytes_match(a, b, icase)) {
              ok = false;
              compared = j + 1;
              break;
            }
          }
          i += compared;
          if (!st.consume_steps(compared >> 4))
            return MatchResult::OutOfMemory;
          if (!ok)
            break;
        }
        if (ok) {
          if (!st.push_exec(inst.out1, pos + len))
            return MatchResult::OutOfMemory;
        }
        break;
      }
      case BtOp::Jump:
        if (!st.push_exec(inst.out1, pos))
          return MatchResult::OutOfMemory;
        break;
      case BtOp::TagEvent:
        if (!st.push_event(pos, inst.rank, static_cast<BtEventKind>(inst.aux)))
          return MatchResult::OutOfMemory;
        if (!st.push_exec(inst.out1, pos))
          return MatchResult::OutOfMemory;
        break;
      case BtOp::Split:
        // Push out2 before out1 so LIFO tries the left branch first.
        if (!st.push_exec(inst.out2, pos) || !st.push_exec(inst.out1, pos))
          return MatchResult::OutOfMemory;
        break;
      case BtOp::GroupOpen: {
        const uint16_t gid = static_cast<uint16_t>(inst.val & 0xFFFFu);
        const uint16_t g_last =
            static_cast<uint16_t>((inst.val >> 16) & 0xFFFFu);
        if (st.track_events &&
            !st.push_event(pos, inst.rank, BtEventKind::Open))
          return MatchResult::OutOfMemory;
        if (gid > 0 && gid <= st.num_groups) {
          if (!st.push_restore_cap(gid, st.caps[gid]))
            return MatchResult::OutOfMemory;
          st.caps[gid] = {static_cast<int32_t>(pos), UNSET_POS};
          const uint16_t reset_end =
              cpp::min(g_last, static_cast<uint16_t>(st.num_groups));
          for (uint16_t g = static_cast<uint16_t>(gid + 1); g <= reset_end;
               ++g) {
            if (st.caps[g].so != UNSET_POS || st.caps[g].eo != UNSET_POS) {
              if (!st.push_restore_cap(g, st.caps[g]))
                return MatchResult::OutOfMemory;
              st.caps[g] = {UNSET_POS, UNSET_POS};
            }
          }
        }
        if (!st.push_exec(inst.out1, pos))
          return MatchResult::OutOfMemory;
        break;
      }
      case BtOp::GroupClose: {
        const uint16_t gid = static_cast<uint16_t>(inst.val);
        if (st.track_events &&
            !st.push_event(pos, inst.rank, BtEventKind::Close))
          return MatchResult::OutOfMemory;
        if (gid > 0 && gid <= st.num_groups) {
          if (!st.push_restore_cap(gid, st.caps[gid]))
            return MatchResult::OutOfMemory;
          st.caps[gid].eo = static_cast<int32_t>(pos);
        }
        if (!st.push_exec(inst.out1, pos))
          return MatchResult::OutOfMemory;
        break;
      }
      case BtOp::ResetGroups: {
        const uint16_t g_first = static_cast<uint16_t>(inst.val & 0xFFFFu);
        const uint16_t g_last =
            static_cast<uint16_t>((inst.val >> 16) & 0xFFFFu);
        if (g_first > 0 && g_first <= st.num_groups) {
          const uint16_t reset_end =
              cpp::min(g_last, static_cast<uint16_t>(st.num_groups));
          for (uint16_t g = g_first; g <= reset_end; ++g) {
            if (st.caps[g].so != UNSET_POS || st.caps[g].eo != UNSET_POS) {
              if (!st.push_restore_cap(g, st.caps[g]))
                return MatchResult::OutOfMemory;
              st.caps[g] = {UNSET_POS, UNSET_POS};
            }
          }
        }
        if (!st.push_exec(inst.out1, pos))
          return MatchResult::OutOfMemory;
        break;
      }
      case BtOp::RepEnter: {
        const uint16_t rep_id = static_cast<uint16_t>(inst.val);
        const RepMeta &meta = st.prog.repeats[rep_id];
        if (!st.push_restore_rep(rep_id, st.rep_states[rep_id]))
          return MatchResult::OutOfMemory;
        st.rep_states[rep_id] = RepState{};
        if (meta.g_first > 0 && meta.g_first <= st.num_groups) {
          const uint16_t reset_end =
              cpp::min(meta.g_last, static_cast<uint16_t>(st.num_groups));
          for (uint16_t g = meta.g_first; g <= reset_end; ++g) {
            if (st.caps[g].so != UNSET_POS || st.caps[g].eo != UNSET_POS) {
              if (!st.push_restore_cap(g, st.caps[g]))
                return MatchResult::OutOfMemory;
              st.caps[g] = {UNSET_POS, UNSET_POS};
            }
          }
        }
        if (!st.push_exec(inst.out1, pos))
          return MatchResult::OutOfMemory;
        break;
      }
      case BtOp::RepLoop: {
        const uint16_t rep_id = static_cast<uint16_t>(inst.val);
        const RepMeta &meta = st.prog.repeats[rep_id];
        const RepState cur_rs = st.rep_states[rep_id];
        bool force_stop_loop = false;

        if (cur_rs.count > 0 && pos == cur_rs.start_pos) {
          if (cur_rs.count > meta.min) {
            if (!meta.body_has_backref_group && cur_rs.count > 1)
              break; // POSIX nullsubexpr: forbid trailing empty after non-empty.
            force_stop_loop = true;
          } else if (cur_rs.count == meta.min) {
            force_stop_loop = true;
          }
        }

        const bool can_exit = cur_rs.count >= meta.min;
        const bool can_more =
            !force_stop_loop &&
            (meta.max == REPEAT_INF || cur_rs.count < meta.max);

        // Push exit branch first so LIFO tries greedy continuation first.
        if (can_exit) {
          if (!st.push_exec(inst.out2, pos))
            return MatchResult::OutOfMemory;
        }
        if (can_more) {
          if (!st.push_restore_rep(rep_id, cur_rs))
            return MatchResult::OutOfMemory;
          const uint16_t next_count =
              cur_rs.count < UINT16_MAX
                  ? static_cast<uint16_t>(cur_rs.count + 1)
                  : UINT16_MAX;
          st.rep_states[rep_id] = {next_count, 0, pos};
          if (!st.push_exec(inst.out1, pos))
            return MatchResult::OutOfMemory;
        }
        break;
      }
      }
    }

    if (st.has_best) {
      if (!pmatch.empty()) {
        for (size_t i = 0; i < pmatch.size(); ++i) {
          pmatch[i].rm_so = -1;
          pmatch[i].rm_eo = -1;
        }
        pmatch[0].rm_so = base_offset + static_cast<regoff_t>(start);
        pmatch[0].rm_eo = base_offset + static_cast<regoff_t>(st.best_end);
        const size_t tracked = cpp::min(pmatch.size() - 1, st.num_groups);
        for (size_t g = 1; g <= tracked; ++g) {
          const CaptureSpan &c = st.best_caps[g];
          if (c.so >= 0 && c.eo >= c.so) {
            pmatch[g].rm_so = base_offset + static_cast<regoff_t>(c.so);
            pmatch[g].rm_eo = base_offset + static_cast<regoff_t>(c.eo);
          }
        }
      }
      return MatchResult::Match;
    }
  }

  return MatchResult::NoMatch;
}

} // namespace regex
} // namespace LIBC_NAMESPACE_DECL
