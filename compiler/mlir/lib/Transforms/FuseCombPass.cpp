#include "pyc/Transforms/Passes.h"
#include "pyc/Transforms/StateOptimization.h"

#include "pyc/Dialect/PYC/PYCOps.h"

#include "mlir/Dialect/Arith/IR/Arith.h"
#include "mlir/Dialect/Func/IR/FuncOps.h"
#include "mlir/IR/Builders.h"
#include "mlir/IR/IRMapping.h"
#include "mlir/Pass/Pass.h"
#include "mlir/IR/BuiltinAttributes.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/SetVector.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/StringRef.h"

#include <algorithm>
#include <cassert>
#include <cstdint>
#include <functional>
#include <map>
#include <numeric>
#include <optional>
#include <queue>
#include <string>
#include <vector>

using namespace mlir;

namespace pyc {
namespace {

static constexpr std::pair<llvm::StringLiteral, FuseCombPartition>
    fuseCombPartitions[] = {
        {"signature", FuseCombPartition::Signature},
        {"gsim", FuseCombPartition::Gsim},
        {"essent", FuseCombPartition::Essent},
};

static bool isFusableCombKind(Operation *op) {
  return isa<pyc::ConstantOp,
             pyc::AddOp,
             pyc::SubOp,
             pyc::MulOp,
             pyc::UdivOp,
             pyc::UremOp,
             pyc::SdivOp,
             pyc::SremOp,
             pyc::MuxOp,
             pyc::AndOp,
             pyc::OrOp,
             pyc::XorOp,
             pyc::NotOp,
             pyc::ConcatOp,
             pyc::PrioSelectOp,
             pyc::IndexedSelectOp,
             pyc::AliasOp,
             pyc::ResetActiveOp,
             pyc::EqOp,
             pyc::UltOp,
             pyc::SltOp,
             pyc::TruncOp,
             pyc::ZextOp,
             pyc::SextOp,
             pyc::ExtractOp,
             pyc::ShliOp,
             pyc::LshriOp,
             pyc::AshriOp,
             pyc::ShlOp,
             pyc::LshrOp,
             pyc::AshrOp,
             arith::SelectOp>(op);
}

static bool isFusableCombOp(Operation *op) {
  if (shouldKeepStateOptimization(op) || hasStableStateName(op))
    return false;
  return isFusableCombKind(op);
}

// Observation attributes keep a plain combinational op out of a fusable run.
// Move them onto a leaf alias at the end of the block: the computation then
// fuses, and probes read the same value through the alias.  An alias only
// forwards its source, so its readers take the source directly and the alias
// itself becomes that leaf, or goes away when it carries no attributes.
static void detachObservationAttrs(Block &block) {
  OpBuilder builder(block.getTerminator());
  llvm::SmallVector<Operation *> pinned;
  for (Operation &op : block.without_terminator())
    if (isa<pyc::AliasOp>(op) || (op.getNumResults() == 1 &&
                                  !isFusableCombOp(&op) &&
                                  isFusableCombKind(&op)))
      pinned.push_back(&op);
  for (Operation *op : pinned) {
    if (auto alias = dyn_cast<pyc::AliasOp>(op)) {
      alias.getResult().replaceAllUsesWith(alias.getIn());
      if (alias->getAttrs().empty())
        alias->erase();
      else
        alias->moveBefore(block.getTerminator());
      continue;
    }
    pyc::AliasOp alias = materializeObservationAlias(
        builder, op->getLoc(), op->getResult(0), op);
    for (NamedAttribute attr : alias->getAttrs())
      op->removeAttr(attr.getName());
  }
}

static bool isSourceOp(Operation *op) {
  return isa<pyc::RegOp, pyc::DelayLineOp, pyc::DelayTapOp, pyc::SyncMemNMOp, pyc::CdcSyncOp>(op);
}

// State outputs are fixed during one eval, so state ops never need to sit
// between combinational ops.  Lay the block out as constants, wires, then
// state ops reading combinational values through new wires, keeping every
// combinational run contiguous.
static void hoistSources(Block &block) {
  llvm::SmallVector<Operation *> consts, wires, sources;
  llvm::DenseSet<Operation *> head;
  // An operand left in place must be wirable and must not be state itself
  // (delay_tap requires its delay_line directly).
  auto hoistable = [&](Operation &op) {
    return isSourceOp(&op) && llvm::none_of(op.getOperands(), [&](Value v) {
             Operation *def = v.getDefiningOp();
             return def && !head.count(def) &&
                    (isSourceOp(def) || !isa<IntegerType>(v.getType()));
           });
  };
  for (Operation &op : block.without_terminator()) {
    if (isa<pyc::ConstantOp>(op))
      consts.push_back(&op);
    else if (isa<pyc::WireOp>(op))
      wires.push_back(&op);
    else if (hoistable(op))
      sources.push_back(&op);
    else
      continue;
    head.insert(&op);
  }
  OpBuilder builder(block.getTerminator());
  llvm::DenseMap<Value, Value> wired;
  for (Operation *op : sources)
    for (OpOperand &use : op->getOpOperands()) {
      Value v = use.get();
      Operation *def = v.getDefiningOp();
      if (!def || head.count(def))
        continue;
      Value &w = wired[v];
      if (!w) {
        w = builder.create<pyc::WireOp>(op->getLoc(), v.getType());
        builder.create<pyc::AssignOp>(op->getLoc(), w, v);
        wires.push_back(w.getDefiningOp());
      }
      use.set(w);
    }
  Operation *prev = nullptr;
  for (Operation *op : llvm::concat<Operation *>(consts, wires, sources)) {
    if (prev)
      op->moveAfter(prev);
    else
      op->moveBefore(&block.front());
    prev = op;
  }
}

// Ports and delay taps are polled on every pass by each comb reading them.
// Read them through one comb instead, so the other combs wake on dirty bits.
static void latchPolledInputs(ArrayRef<Operation *> run) {
  llvm::SetVector<Value> polled;
  for (Operation *op : run)
    for (Value v : op->getOperands())
      if ((!v.getDefiningOp() || v.getDefiningOp<pyc::DelayTapOp>()) &&
          isa<IntegerType>(v.getType()))
        polled.insert(v);
  if (polled.empty())
    return;
  OpBuilder builder(run.front());
  auto latch = builder.create<pyc::CombOp>(
      run.front()->getLoc(), ValueRange(polled.getArrayRef()).getTypes(), polled.getArrayRef());
  Block *body = new Block();
  latch.getBody().push_back(body);
  for (Value v : polled)
    body->addArgument(v.getType(), latch.getLoc());
  OpBuilder::atBlockEnd(body).create<pyc::YieldOp>(latch.getLoc(), body->getArguments());
  llvm::DenseSet<Operation *> inRun(run.begin(), run.end());
  for (auto [i, v] : llvm::enumerate(polled))
    Value(v).replaceUsesWithIf(latch.getResult(i),
                               [&](OpOperand &use) { return inRun.contains(use.getOwner()); });
}

// Split a combinational run into groups that wake on their own inputs, and
// lay them out before `end`, adding each group's first op to cuts.  Ops are
// grouped by the set of run inputs they read through any path.  An operand
// reads a subset of what its user reads, so ordering groups by set size and
// then id is topological.  A group whose users, or whose operands, all lie
// in one other group then joins it under that group's key, which keeps the
// order topological; visiting groups from the far side keeps each one's
// edges complete at its turn.
static void splitRun(ArrayRef<Operation *> run, Operation *end,
                     llvm::DenseSet<Operation *> &cuts) {
  if (run.size() < 2)
    return;
  latchPolledInputs(run);
  std::map<std::vector<unsigned>, unsigned> sigIds;
  std::vector<const std::vector<unsigned> *> sigs;
  llvm::DenseMap<Value, unsigned> inputs;
  llvm::DenseMap<Operation *, unsigned> group;
  for (Operation *op : run) {
    std::vector<unsigned> sig, one, merged;
    for (Value v : op->getOperands()) {
      Operation *def = v.getDefiningOp();
      if (def && isa<pyc::ConstantOp>(def))
        continue;
      auto it = group.find(def);
      if (it == group.end())
        one = {inputs.try_emplace(v, inputs.size()).first->second};
      const std::vector<unsigned> &add = it == group.end() ? one : *sigs[it->second];
      merged.clear();
      std::set_union(sig.begin(), sig.end(), add.begin(), add.end(),
                     std::back_inserter(merged));
      sig.swap(merged);
    }
    auto [it, fresh] = sigIds.try_emplace(std::move(sig), sigs.size());
    if (fresh)
      sigs.push_back(&it->first);
    group[op] = it->second;
  }

  unsigned n = sigs.size();
  std::vector<unsigned> parent(n);
  std::iota(parent.begin(), parent.end(), 0);
  llvm::SmallVector<std::pair<unsigned, unsigned>> edges;
  for (Operation *op : run)
    for (Value v : op->getOperands())
      if (auto it = group.find(v.getDefiningOp()); it != group.end() && it->second != group[op])
        edges.emplace_back(it->second, group[op]);
  auto find = [&](unsigned g) {
    while (parent[g] != g)
      g = parent[g] = parent[parent[g]];
    return g;
  };
  auto key = [&](unsigned g) { return std::make_pair(sigs[g]->size(), g); };
  auto joinSole = [&](bool toUser) {
    std::vector<llvm::SmallVector<unsigned, 2>> next(n);
    for (auto [from, to] : edges)
      if (unsigned a = find(from), b = find(to); a != b)
        toUser ? next[a].push_back(b) : next[b].push_back(a);
    llvm::SmallVector<unsigned> roots;
    for (unsigned g = 0; g < n; ++g)
      if (find(g) == g)
        roots.push_back(g);
    llvm::sort(roots, [&](unsigned a, unsigned b) { return (key(a) < key(b)) != toUser; });
    for (unsigned g : roots) {
      if (next[g].empty())
        continue;
      unsigned to = find(next[g].front());
      if (llvm::all_of(next[g], [&](unsigned u) { return find(u) == to; }))
        parent[g] = to;
    }
  };
  joinSole(true);
  joinSole(false);

  llvm::SmallVector<std::pair<std::pair<size_t, unsigned>, unsigned>> order;
  for (auto [i, op] : llvm::enumerate(run))
    order.emplace_back(key(find(group[op])), i);
  llvm::sort(order);
  for (auto [i, entry] : llvm::enumerate(order)) {
    Operation *op = run[entry.second];
    op->moveBefore(end);
    if (i == 0 || order[i - 1].first != entry.first)
      cuts.insert(op);
  }
}

// GSIM III-A supernode partition: pre-group correlated ops (sole successor,
// sole predecessor, same predecessors), then grow supernodes by edge
// connectivity with a size cap, and emit groups in topological order.
static void splitRunGsim(ArrayRef<Operation *> run, Operation *end,
                         llvm::DenseSet<Operation *> &cuts,
                         const FuseCombGsimOptions &options) {
  if (run.size() < 2)
    return;
  latchPolledInputs(run);
  llvm::SmallVector<Operation *> constOps, realOps;
  for (Operation *op : run) {
    if (isa<pyc::ConstantOp>(op))
      constOps.push_back(op);
    else
      realOps.push_back(op);
  }
  if (realOps.size() < 2)
    return;
  const unsigned n = realOps.size();
  llvm::DenseMap<Operation *, unsigned> opNode;
  opNode.reserve(n);
  for (auto [i, op] : llvm::enumerate(realOps))
    opNode[op] = static_cast<unsigned>(i);

  // Graph nodes are the run's ops plus virtual nodes for external inputs.
  llvm::DenseMap<Value, unsigned> extNode;
  llvm::SmallVector<llvm::SmallVector<unsigned, 4>> preds(n), succs(n);
  for (unsigned i = 0; i < n; ++i) {
    for (Value v : realOps[i]->getOperands()) {
      Operation *def = v.getDefiningOp();
      if (def && isa<pyc::ConstantOp>(def))
        continue;
      unsigned p;
      if (def) {
        if (auto it = opNode.find(def); it != opNode.end()) {
          p = it->second;
          if (p == i)
            continue;
          preds[i].push_back(p);
          continue;
        }
      }
      p = extNode.try_emplace(v, n + extNode.size()).first->second;
      preds[i].push_back(p);
    }
    llvm::sort(preds[i]);
    preds[i].erase(std::unique(preds[i].begin(), preds[i].end()),
                   preds[i].end());
    for (unsigned p : preds[i])
      if (p < n)
        succs[p].push_back(i);
  }
  for (unsigned i = 0; i < n; ++i) {
    llvm::sort(succs[i]);
    succs[i].erase(std::unique(succs[i].begin(), succs[i].end()),
                   succs[i].end());
  }

  llvm::SmallVector<unsigned> parent(n);
  std::iota(parent.begin(), parent.end(), 0);
  llvm::SmallVector<unsigned> csize(n, 1);
  llvm::SmallVector<llvm::SmallVector<unsigned, 4>> members(n);
  for (unsigned i = 0; i < n; ++i)
    members[i].push_back(i);
  llvm::SmallVector<llvm::DenseSet<unsigned>> cSucc(n), cPred(n);
  llvm::SmallVector<llvm::SmallVector<unsigned, 2>> cExt(n);
  for (unsigned u = 0; u < n; ++u) {
    for (unsigned s : succs[u]) {
      cSucc[u].insert(s);
      cPred[s].insert(u);
    }
    for (unsigned p : preds[u])
      if (p >= n)
        cExt[u].push_back(p);
  }

  auto findRoot = [&](unsigned x) {
    unsigned r = x;
    while (parent[r] != r)
      r = parent[r];
    while (parent[x] != r) {
      unsigned next = parent[x];
      parent[x] = r;
      x = next;
    }
    return r;
  };
  auto collectRoots = [&]() {
    llvm::SmallVector<unsigned, 16> roots;
    for (unsigned i = 0; i < n; ++i)
      if (parent[i] == i)
        roots.push_back(i);
    return roots;
  };
  auto mergeInto = [&](unsigned from, unsigned to) {
    llvm::SmallVector<unsigned, 8> fromSucc(cSucc[from].begin(),
                                            cSucc[from].end());
    llvm::SmallVector<unsigned, 8> fromPred(cPred[from].begin(),
                                            cPred[from].end());
    for (unsigned y : fromSucc) {
      if (y == to)
        continue;
      cPred[y].erase(from);
      cPred[y].insert(to);
      cSucc[to].insert(y);
    }
    for (unsigned p : fromPred) {
      if (p == to)
        continue;
      cSucc[p].erase(from);
      cSucc[p].insert(to);
      cPred[to].insert(p);
    }
    cSucc[to].erase(from);
    cPred[to].erase(from);
    cSucc[from].clear();
    cPred[from].clear();
    parent[from] = to;
    csize[to] += csize[from];
    members[to].append(members[from].begin(), members[from].end());
    members[from].clear();
    llvm::SmallVector<unsigned, 4> ext;
    std::set_union(cExt[to].begin(), cExt[to].end(), cExt[from].begin(),
                   cExt[from].end(), std::back_inserter(ext));
    cExt[to].swap(ext);
    cExt[from].clear();
  };

  auto canMerge = [&](unsigned a, unsigned b) {
    return a != b && csize[a] + csize[b] <= options.maxSupernodeSize;
  };
  // Pre-group: each merge keeps the cluster graph acyclic (sole successor,
  // sole predecessor, or identical predecessor sets), so no reachability
  // check is needed here.
  auto joinSoleSuccessors = [&]() {
    bool changed = false;
    for (unsigned r : collectRoots()) {
      if (parent[r] != r || cSucc[r].size() != 1)
        continue;
      unsigned target = *cSucc[r].begin();
      if (!canMerge(r, target))
        continue;
      if (csize[r] < csize[target])
        mergeInto(r, target);
      else
        mergeInto(target, r);
      changed = true;
    }
    return changed;
  };
  auto joinSolePredecessors = [&]() {
    bool changed = false;
    for (unsigned r : collectRoots()) {
      if (parent[r] != r || cPred[r].size() != 1 || !cExt[r].empty())
        continue;
      unsigned pred = *cPred[r].begin();
      if (!canMerge(r, pred))
        continue;
      if (csize[r] < csize[pred])
        mergeInto(r, pred);
      else
        mergeInto(pred, r);
      changed = true;
    }
    return changed;
  };
  auto joinSiblings = [&]() {
    bool changed = false;
    std::map<std::vector<unsigned>, llvm::SmallVector<unsigned, 4>> groups;
    for (unsigned r : collectRoots()) {
      std::vector<unsigned> key(cPred[r].begin(), cPred[r].end());
      llvm::sort(key);
      key.insert(key.end(), cExt[r].begin(), cExt[r].end());
      if (key.empty())
        continue;
      groups[std::move(key)].push_back(r);
    }
    for (auto &entry : groups) {
      auto &roots = entry.second;
      if (roots.size() < 2)
        continue;
      unsigned base = roots.front();
      for (size_t i = 1; i < roots.size(); ++i) {
        unsigned other = roots[i];
        if (parent[base] != base)
          base = findRoot(base);
        if (!canMerge(base, other)) {
          base = other;
          continue;
        }
        mergeInto(other, base);
        changed = true;
      }
    }
    return changed;
  };
  bool changed = true;
  while (changed) {
    changed = false;
    changed |= joinSoleSuccessors();
    changed |= joinSolePredecessors();
    changed |= joinSiblings();
  }

  // Kernighan-style growth: seed with the highest-degree remaining cluster,
  // then absorb the most connected neighbor that fits the size cap and keeps
  // the quotient acyclic.
  llvm::SmallVector<unsigned> roots = collectRoots();
  std::map<unsigned, std::map<unsigned, unsigned>> weight;
  for (unsigned u = 0; u < n; ++u)
    for (unsigned s : succs[u]) {
      unsigned ru = findRoot(u), rv = findRoot(s);
      if (ru == rv)
        continue;
      weight[ru][rv] += 1;
      weight[rv][ru] += 1;
    }
  std::vector<char> sealed(n, 0);
  std::vector<unsigned> seen(n, 0);
  unsigned stamp = 0;
  auto reaches = [&](unsigned from, unsigned target) {
    ++stamp;
    llvm::SmallVector<unsigned, 16> stack;
    for (unsigned s : cSucc[from]) {
      if (s == target || seen[s] == stamp)
        continue;
      seen[s] = stamp;
      stack.push_back(s);
    }
    while (!stack.empty()) {
      unsigned u = stack.pop_back_val();
      if (u == target)
        return true;
      for (unsigned v : cSucc[u]) {
        if (seen[v] == stamp)
          continue;
        seen[v] = stamp;
        stack.push_back(v);
      }
    }
    return false;
  };
  auto mergeKeepsAcyclic = [&](unsigned a, unsigned b) {
    if (a == b)
      return true;
    if (cSucc[a].size() == 1 && *cSucc[a].begin() == b)
      return true;
    if (cSucc[b].size() == 1 && *cSucc[b].begin() == a)
      return true;
    if (cPred[a].size() == 1 && *cPred[a].begin() == b)
      return true;
    if (cPred[b].size() == 1 && *cPred[b].begin() == a)
      return true;
    return !reaches(a, b) && !reaches(b, a);
  };
  while (true) {
    unsigned seed = n;
    unsigned bestDeg = 0;
    for (unsigned r : roots) {
      if (parent[r] != r || sealed[r])
        continue;
      unsigned deg = 0;
      for (auto &[z, w] : weight[r])
        if (parent[z] == z && !sealed[z])
          deg += w;
      if (seed == n || deg > bestDeg) {
        seed = r;
        bestDeg = deg;
      }
    }
    if (seed == n)
      break;
    unsigned super = seed;
    sealed[super] = 1;
    unsigned cap = options.maxSupernodeSize - csize[super];
    while (cap > 0) {
      unsigned best = n;
      unsigned bestScore = 0;
      for (auto &[z, w] : weight[super]) {
        if (w == 0 || parent[z] != z || sealed[z] || csize[z] > cap)
          continue;
        if (best != n && (w < bestScore || (w == bestScore && z > best)))
          continue;
        if (!mergeKeepsAcyclic(super, z))
          continue;
        best = z;
        bestScore = w;
      }
      if (best == n)
        break;
      unsigned x = best;
      unsigned sx = csize[x];
      for (auto &[z, w] : weight[x]) {
        if (z == super)
          continue;
        weight[z].erase(x);
        weight[z][super] += w;
        weight[super][z] += w;
      }
      weight[super].erase(x);
      weight[x].clear();
      mergeInto(x, super);
      cap -= sx;
    }
  }

  llvm::SmallVector<unsigned> finalRoots;
  std::vector<unsigned> indeg(n, 0);
  std::vector<unsigned> firstIdx(n, n);
  for (unsigned r : roots) {
    if (parent[r] != r)
      continue;
    finalRoots.push_back(r);
    indeg[r] = cPred[r].size();
    for (unsigned m : members[r])
      firstIdx[r] = std::min(firstIdx[r], m);
  }
  using ReadyItem = std::pair<unsigned, unsigned>;
  std::priority_queue<ReadyItem, std::vector<ReadyItem>,
                      std::greater<ReadyItem>>
      ready;
  for (unsigned r : finalRoots)
    if (indeg[r] == 0)
      ready.emplace(firstIdx[r], r);
  llvm::SmallVector<unsigned, 16> order;
  while (!ready.empty()) {
    unsigned r = ready.top().second;
    ready.pop();
    order.push_back(r);
    for (unsigned s : cSucc[r])
      if (indeg[s] > 0 && --indeg[s] == 0)
        ready.emplace(firstIdx[s], s);
  }

  for (Operation *c : constOps)
    c->moveBefore(end);
  if (order.size() != finalRoots.size()) {
    // Defensive fallback: keep original order with one op per comb.
    for (Operation *op : realOps) {
      op->moveBefore(end);
      cuts.insert(op);
    }
    return;
  }
  for (unsigned r : order) {
    llvm::SmallVector<unsigned, 4> mems(members[r].begin(), members[r].end());
    llvm::sort(mems);
    for (auto [i, idx] : llvm::enumerate(mems)) {
      Operation *op = realOps[idx];
      op->moveBefore(end);
      if (i == 0)
        cuts.insert(op);
    }
  }
}

// Host cost of one combinational op, in "bit-ops": the amount of host work
// the generated C++ does for it.  Counting ops would treat a 64-bit add and a
// 1-bit AND alike, and counting result bits would treat a 5-bit compare that
// yields i1 as free, so the cost is driven by the OPERAND widths:
//   concat / extract / zext / trunc / sext / alias : constant (a shift or a
//       rename; the backend emits no arithmetic for them)
//   and / or / xor / not / shifts / comparisons / add / sub : operand width
//       (a 64-bit op costs one machine instruction, a 1-bit op also costs
//       one, so wide ops are only modestly more expensive; width/64 keeps
//       sub-word ops at ~1 unit)
//   mux / selects : data width
//   mul / div / rem : (width/64)^2, they are the only super-linear ops
static uint64_t combOpCost(Operation *op) {
  auto width = [](Value v) -> unsigned {
    if (auto ty = dyn_cast<IntegerType>(v.getType()))
      return ty.getWidth();
    return 64;
  };
  auto opWidth = [width, op]() -> unsigned {
    unsigned w = 1;
    for (Value v : op->getOperands())
      w = std::max(w, width(v));
    return w;
  };
  auto units = [](unsigned w) -> uint64_t { return (w + 63) / 64; };
  if (isa<pyc::ConcatOp, pyc::ExtractOp, pyc::ZextOp, pyc::SextOp,
          pyc::TruncOp, pyc::AliasOp, pyc::ResetActiveOp>(op))
    return 1;
  if (isa<pyc::MulOp, pyc::UdivOp, pyc::UremOp, pyc::SdivOp, pyc::SremOp>(op)) {
    uint64_t u = units(opWidth());
    return u * u * 4;
  }
  if (isa<pyc::MuxOp, pyc::PrioSelectOp, pyc::IndexedSelectOp,
          arith::SelectOp>(op))
    return units(opWidth());
  if (isa<pyc::ConstantOp>(op))
    return 1;
  return units(opWidth());
}

// ESSENT-style acyclic DAG partitioner (MFFC coarsening + single-input /
// sibling / overlap / downward small-part merges + topological ordering).
// External inputs (ports, state sources, polled-input latches) are represented
// as excluded virtual source nodes so input-set similarity and degree metrics
// reflect real shared dependencies without ever merging external values.
//
// Two partition-level budgets keep the result cheap to run, not just small:
//   maxCost : no merge may produce a partition above this host cost.  The MFFC
//             stage honours it too, so a single high-fan-in cone cannot grow
//             without bound.
//   maxWake : no merge may make a partition depend on more than this many
//             distinct state sources (registers / memories / instances).  A
//             partition is re-evaluated whenever any input it reads changes,
//             so a partition fed by many registers is re-evaluated on almost
//             every scheduler pass; that is what turned the top-level Rocket
//             scheduler from 1 pass into 2.6.
class EssentAcyclicPartitioner {
public:
  struct Limits {
    uint64_t maxCost = 0;   // 0 = unlimited
    unsigned maxWake = 0;   // 0 = unlimited
  };

  EssentAcyclicPartitioner(ArrayRef<Operation *> realOps,
                           const llvm::DenseMap<Operation *, unsigned> &opToNode)
      : EssentAcyclicPartitioner(realOps, opToNode, Limits()) {}
  EssentAcyclicPartitioner(ArrayRef<Operation *> realOps,
                           const llvm::DenseMap<Operation *, unsigned> &opToNode,
                           Limits limits)
      : numRealNodes(static_cast<unsigned>(realOps.size())), limits(limits) {
    // Nodes numRealNodes .. are excluded "external" nodes: inputs from
    // outside the run (block arguments, state ops, instances) and -- see
    // EXTERNAL_FANOUT_FIX_D below -- comb ops of other runs.  They share one
    // id space so no two of them collide.
    llvm::DenseMap<Value, unsigned> extInputToNode;
    llvm::DenseMap<Operation *, unsigned> extCombOpToNode;
    auto getOrAddExt = [&](Value v) -> unsigned {
      auto [it, inserted] = extInputToNode.try_emplace(
          v, numRealNodes + static_cast<unsigned>(extInputToNode.size()) +
                 static_cast<unsigned>(extCombOpToNode.size()));
      return it->second;
    };

    // EXTERNAL_FANOUT_FIX_D: runs are partitioned one at a time (splitRuns
    // cuts the block at every non-fusable op: instances, registers,
    // assigns), so a comb op in *another* run is invisible to this run's
    // graph.  That hides dependencies that only exist globally:
    //
    //     run 1:  b = w & k            (reads wire w)
    //     [instance]                   <- run boundary (a black box)
    //     run 2:  a = f(x); c = a ^ b  (a drives wire w, c reads b)
    //
    // In run 2's graph a's only fanout is c, so MFFC coarsening absorbs a
    // into c's partition.  Each run is then locally acyclic, but the
    // emitter's global schedule is  comb{b} -> comb{a,c} -> assign(w) ->
    // comb{b}: a cycle, and the C++ falls back to a fixpoint loop.
    //
    // Model every comb op outside the run that is connected to this run as
    // an excluded node with its real edges:  outside -> v  when v reads its
    // result (directly or through a wire),  u -> outside  when it reads a
    // result of this run (directly or through a wire).  extPathExists then
    // sees  a -> [b] -> c  and refuses the merge, so the driver keeps its
    // own partition and the global schedule is a DAG.
    llvm::DenseSet<Operation *> inRun;
    inRun.reserve(realOps.size());
    for (Operation *op : realOps)
      inRun.insert(op);
    Block *runBlock = realOps.front()->getBlock();
    // A comb op of the same block that belongs to another run.
    auto isOutsideCombOp = [&](Operation *op) -> bool {
      return op && op->getBlock() == runBlock && !inRun.contains(op) &&
             isFusableCombOp(op);
    };
    // The outside driver of wire `w`, if w is driven by one comb op that is
    // not part of this run (single-driver wires only).
    auto outsideWireDriver = [&](Value w) -> Operation * {
      Operation *driver = nullptr;
      unsigned drivers = 0;
      for (OpOperand &use : w.getUses()) {
        auto assign = dyn_cast<pyc::AssignOp>(use.getOwner());
        if (!assign || use.getOperandNumber() != 0)
          continue;
        ++drivers;
        driver = assign.getSrc().getDefiningOp();
      }
      if (drivers != 1 || !driver || !isOutsideCombOp(driver))
        return nullptr;
      return driver;
    };
    auto getOrAddExtComb = [&](Operation *op) -> unsigned {
      auto [it, inserted] = extCombOpToNode.try_emplace(
          op, numRealNodes + static_cast<unsigned>(extInputToNode.size()) +
                  static_cast<unsigned>(extCombOpToNode.size()));
      return it->second;
    };

    llvm::SmallVector<std::pair<unsigned, unsigned>> rawEdges;
    llvm::SmallVector<std::pair<unsigned, unsigned>> rawForbidden;
    for (unsigned v = 0; v < numRealNodes; ++v) {
      Operation *op = realOps[v];
      for (Value val : op->getOperands()) {
        Operation *def = val.getDefiningOp();
        if (def && isa<pyc::ConstantOp>(def))
          continue;
        // A wire driven by a comb op of another run: the reader depends on
        // that op (see EXTERNAL_FANOUT_FIX_D), not on an anonymous input.
        if (def && isa<pyc::WireOp>(def)) {
          if (Operation *driver = outsideWireDriver(val)) {
            rawEdges.emplace_back(getOrAddExtComb(driver), v);
            continue;
          }
        } else if (isOutsideCombOp(def)) {
          rawEdges.emplace_back(getOrAddExtComb(def), v);
          continue;
        }
        auto it = opToNode.find(def);
        if (it != opToNode.end()) {
          if (it->second != v)
            rawEdges.emplace_back(it->second, v);
          continue;
        }
        unsigned extId = getOrAddExt(val);
        rawEdges.emplace_back(extId, v);

        // Preserve wire-in-run ordering and forbid fusing a wire reader with
        // the op in the same run that drives that wire via pyc.assign.
        //
        // The dependency edge driver -> reader is added unconditionally: the
        // acyclic-merge check (extPathExists) needs the complete value graph,
        // and whether the driver currently sits before or after the reader in
        // block order is irrelevant once partitions are re-laid-out in
        // topological order.  Dropping the edge when the driver is late
        // (driver > reader) is what let merges create wire-mediated cycles
        // between fused groups (the emitter then falls back to a fixpoint
        // loop over the whole comb schedule).
        //
        // A multiply-assigned wire has no single driver, so for those keep the
        // historical block-order-only edges.
        if (def && isa<pyc::WireOp>(def)) {
          // One pass over the wire's assigns.  A single-driver wire gets the
          // full dependency edge (see above); a multiply-assigned wire has no
          // single driver and keeps the historical block-order-only edges.
          unsigned drivers = 0;
          unsigned soleDriverNode = 0;
          bool soleDriverInRun = false;
          for (OpOperand &use : val.getUses()) {
            auto assign = dyn_cast<pyc::AssignOp>(use.getOwner());
            if (!assign || use.getOperandNumber() != 0)
              continue;
            ++drivers;
            auto srcIt = opToNode.find(assign.getSrc().getDefiningOp());
            if (srcIt == opToNode.end() || srcIt->second == v)
              continue;
            unsigned u = srcIt->second;
            rawForbidden.emplace_back(u, v);
            if (u < v)
              rawEdges.emplace_back(u, v);
            soleDriverNode = u;
            soleDriverInRun = true;
          }
          // Exactly one assign whose driver is another op of this run: the
          // late-driver case (u > v) was skipped above, add it now.
          if (drivers == 1 && soleDriverInRun && soleDriverNode > v)
            rawEdges.emplace_back(soleDriverNode, v);
        }
        // WIRE_EDGE_FIX_C: end
      }
    }

    // EXTERNAL_FANOUT_FIX_D, fanout side: an op of this run whose result is
    // read by a comb op of another run -- directly, or through a wire it
    // drives -- depends-on-nothing locally but is a real predecessor of that
    // outside op.  Add  u -> [outside]  so that a path  u -> [b] -> c
    // (c in this run reads b) is visible to extPathExists and the merge
    // stages refuse to fold u into c's partition.
    for (unsigned v = 0; v < numRealNodes; ++v) {
      Operation *op = realOps[v];
      for (Value r : op->getResults()) {
        for (OpOperand &use : r.getUses()) {
          Operation *user = use.getOwner();
          if (auto assign = dyn_cast<pyc::AssignOp>(user);
              assign && use.getOperandNumber() == 1 &&
              assign.getSrc() == r) {
            for (OpOperand &wu : assign.getDst().getUses()) {
              Operation *rd = wu.getOwner();
              if (isOutsideCombOp(rd))
                rawEdges.emplace_back(v, getOrAddExtComb(rd));
            }
          } else if (isOutsideCombOp(user)) {
            rawEdges.emplace_back(v, getOrAddExtComb(user));
          }
        }
      }
    }

    numTotalNodes = numRealNodes + static_cast<unsigned>(extInputToNode.size()) +
                    static_cast<unsigned>(extCombOpToNode.size());
    inNeigh.resize(numTotalNodes);
    outNeigh.resize(numTotalNodes);
    idToMergeId.resize(numTotalNodes);
    members.resize(numTotalNodes);
    alive.assign(numTotalNodes, 1);
    excluded.assign(numTotalNodes, 0);
    visitStamp.assign(numTotalNodes, 0);
    level.assign(numTotalNodes, 0);

    for (unsigned i = 0; i < numTotalNodes; ++i) {
      idToMergeId[i] = i;
      members[i].push_back(i);
      if (i >= numRealNodes)
        excluded[i] = 1;
    }
    for (auto [u, v] : rawEdges) {
      outNeigh[u].push_back(v);
      inNeigh[v].push_back(u);
    }
    for (unsigned i = 0; i < numTotalNodes; ++i) {
      sortUnique(inNeigh[i]);
      sortUnique(outNeigh[i]);
    }

    // Per-partition host cost and set of state sources that wake it.
    cost.assign(numTotalNodes, 0);
    wake.assign(numTotalNodes, {});
    for (unsigned v = 0; v < numRealNodes; ++v) {
      cost[v] = combOpCost(realOps[v]);
      for (Value val : realOps[v]->getOperands()) {
        Operation *def = val.getDefiningOp();
        if (def && isSourceOp(def))
          wake[v].push_back(def);
      }
      llvm::sort(wake[v]);
      wake[v].erase(std::unique(wake[v].begin(), wake[v].end()), wake[v].end());
    }

    if (!rawForbidden.empty()) {
      hasForbidden = true;
      forbidden.resize(numTotalNodes);
      for (auto [u, v] : rawForbidden) {
        forbidden[u].push_back(v);
        forbidden[v].push_back(u);
      }
      for (unsigned i = 0; i < numTotalNodes; ++i)
        sortUnique(forbidden[i]);
    }
  }

  void partition(unsigned smallPartCutoff) {
    coarsenWithMFFCs();
    mergeSingleInputPartsIntoParents(smallPartCutoff);
    mergeSmallSiblings(smallPartCutoff);
    mergeSmallParts(smallPartCutoff, 0.5);
    mergeSmallPartsDown(smallPartCutoff);
    mergeSmallParts(2 * smallPartCutoff, 0.25);
  }

  // Returns live non-excluded partition IDs in valid topological order.
  llvm::SmallVector<unsigned> topoSortPartitions() const {
    llvm::SmallVector<unsigned> inDeg(numTotalNodes, 0);
    llvm::SmallVector<unsigned> queue;
    unsigned liveRealParts = 0;
    for (unsigned id = 0; id < numTotalNodes; ++id) {
      if (!alive[id] || excluded[id])
        continue;
      ++liveRealParts;
      unsigned deg = 0;
      for (unsigned p : inNeigh[id])
        if (alive[p] && !excluded[p])
          ++deg;
      inDeg[id] = deg;
      if (deg == 0)
        queue.push_back(id);
    }

    llvm::SmallVector<unsigned> order;
    order.reserve(liveRealParts);
    for (size_t head = 0; head < queue.size(); ++head) {
      unsigned u = queue[head];
      order.push_back(u);
      for (unsigned v : outNeigh[u]) {
        if (!alive[v] || excluded[v])
          continue;
        if (--inDeg[v] == 0)
          queue.push_back(v);
      }
    }
    if (order.size() != liveRealParts) {
      // The partition graph is cyclic: some merge joined the two ends of a
      // dependency path.  Report the surviving strongly connected components
      // instead of silently dropping their members (a Release build has no
      // assert here, and the caller would then re-lay-out only part of the
      // run while the rest keeps its block order).
      llvm::SmallVector<uint8_t> placed(numTotalNodes, 0);
      for (unsigned id : order)
        placed[id] = 1;
      llvm::errs() << "[fuse-comb] partition graph is cyclic: "
                   << (liveRealParts - order.size()) << " of "
                   << liveRealParts << " partitions are on a cycle.\n";
      llvm::DenseSet<unsigned> onCycle;
      for (unsigned id = 0; id < numTotalNodes; ++id)
        if (alive[id] && !excluded[id] && !placed[id])
          onCycle.insert(id);
      unsigned shown = 0;
      for (unsigned id : onCycle) {
        if (shown++ == 24)
          break;
        llvm::errs() << "    partition " << id << " (" << members[id].size()
                     << " ops) <-";
        for (unsigned p : inNeigh[id])
          if (onCycle.contains(p))
            llvm::errs() << " " << p;
        llvm::errs() << "\n";
      }
      // Keep every op: append the cyclic partitions in block order so the
      // caller still covers all of them exactly once.
      llvm::SmallVector<unsigned> rest(onCycle.begin(), onCycle.end());
      llvm::sort(rest);
      for (unsigned id : rest)
        order.push_back(id);
      return order;
    }
    return order;
  }

  llvm::SmallVector<unsigned, 4> &getMembers(unsigned partId) {
    return members[partId];
  }

  // One line per run to stderr: partitions, ops, cost and wake-set spread.
  // Only with pyc-fuse-comb partition-stats; meant for tuning the two
  // budgets, not for normal builds.
  void printStats(StringRef func, ArrayRef<Operation *> realOps,
                  ArrayRef<unsigned> topoParts) const {
    uint64_t maxCost = 0, totCost = 0;
    unsigned maxWake = 0, maxMembers = 0;
    for (unsigned id : topoParts) {
      maxCost = std::max(maxCost, cost[id]);
      totCost += cost[id];
      maxWake = std::max<unsigned>(maxWake, wake[id].size());
      maxMembers = std::max<unsigned>(maxMembers, members[id].size());
    }
    std::string line;
    llvm::raw_string_ostream os(line);
    os << "[fuse-comb] " << func << " ops=" << realOps.size()
       << " parts=" << topoParts.size()
       << " cost(max/avg)=" << maxCost << "/"
       << (topoParts.empty() ? 0 : totCost / topoParts.size())
       << " wake(max)=" << maxWake
       << " members(max)=" << maxMembers
       << " limits(cost=" << limits.maxCost
       << ", wake=" << limits.maxWake << ")\n";
    // One write: the pass manager runs functions on several threads and
    // interleaved partial lines are unreadable.
    llvm::errs() << os.str();
  }

private:
  unsigned numRealNodes = 0;
  unsigned numTotalNodes = 0;
  bool hasForbidden = false;
  Limits limits;
  mutable bool levelsValid = false;

  std::vector<llvm::SmallVector<unsigned, 4>> inNeigh;
  std::vector<llvm::SmallVector<unsigned, 4>> outNeigh;
  std::vector<llvm::SmallVector<unsigned, 2>> forbidden;
  std::vector<unsigned> idToMergeId;
  std::vector<llvm::SmallVector<unsigned, 4>> members;
  std::vector<uint64_t> cost;                           // host cost per partition
  std::vector<llvm::SmallVector<Operation *, 2>> wake;  // waking state sources
  std::vector<uint8_t> alive;
  std::vector<uint8_t> excluded;

  mutable std::vector<unsigned> visitStamp;
  mutable unsigned curStamp = 0;
  mutable std::vector<unsigned> level;

  template <unsigned N>
  static void sortUnique(llvm::SmallVector<unsigned, N> &vec) {
    llvm::sort(vec);
    vec.erase(std::unique(vec.begin(), vec.end()), vec.end());
  }

  static unsigned countIntersectionSorted(ArrayRef<unsigned> a,
                                          ArrayRef<unsigned> b) {
    unsigned count = 0;
    size_t i = 0, j = 0;
    while (i < a.size() && j < b.size()) {
      if (a[i] < b[j]) {
        ++i;
      } else if (b[j] < a[i]) {
        ++j;
      } else {
        ++count;
        ++i;
        ++j;
      }
    }
    return count;
  }

  static int countUnionExcludingPair(ArrayRef<unsigned> a, ArrayRef<unsigned> b,
                                     unsigned ex1, unsigned ex2) {
    int count = 0;
    size_t i = 0, j = 0;
    while (i < a.size() || j < b.size()) {
      unsigned v;
      if (j == b.size() || (i < a.size() && a[i] < b[j])) {
        v = a[i++];
      } else if (i == a.size() || b[j] < a[i]) {
        v = b[j++];
      } else {
        v = a[i++];
        ++j;
      }
      if (v != ex1 && v != ex2)
        ++count;
    }
    return count;
  }

  bool isForbiddenPair(unsigned a, unsigned b) const {
    if (!hasForbidden)
      return false;
    const auto &fa = forbidden[a];
    return std::binary_search(fa.begin(), fa.end(), b);
  }

  // Would merging `sources` into `dest` stay inside the cost / wake budgets?
  // A single op always fits, whatever its cost, so every op ends up in some
  // partition.
  bool withinLimits(unsigned dest, ArrayRef<unsigned> sources) const {
    if (limits.maxCost == 0 && limits.maxWake == 0)
      return true;
    uint64_t total = cost[dest];
    for (unsigned s : sources)
      total += cost[s];
    if (limits.maxCost && total > limits.maxCost)
      return false;
    if (limits.maxWake) {
      llvm::SmallVector<Operation *, 8> srcs(wake[dest].begin(),
                                             wake[dest].end());
      for (unsigned s : sources)
        srcs.append(wake[s]);
      llvm::sort(srcs);
      srcs.erase(std::unique(srcs.begin(), srcs.end()), srcs.end());
      if (srcs.size() > limits.maxWake)
        return false;
    }
    return true;
  }

  bool hasForbiddenMerge(ArrayRef<unsigned> ids) const {
    if (!hasForbidden)
      return false;
    for (size_t i = 0; i < ids.size(); ++i)
      for (size_t j = i + 1; j < ids.size(); ++j)
        if (isForbiddenPair(ids[i], ids[j]))
          return true;
    return false;
  }

  void recomputeLevels() const {
    if (levelsValid)
      return;
    llvm::SmallVector<unsigned> inDeg(numTotalNodes, 0);
    llvm::SmallVector<unsigned> queue;
    for (unsigned id = 0; id < numTotalNodes; ++id) {
      level[id] = 0;
      if (!alive[id])
        continue;
      unsigned deg = 0;
      for (unsigned p : inNeigh[id])
        if (alive[p])
          ++deg;
      inDeg[id] = deg;
      if (deg == 0)
        queue.push_back(id);
    }
    for (size_t head = 0; head < queue.size(); ++head) {
      unsigned u = queue[head];
      unsigned nextLvl = level[u] + 1;
      for (unsigned v : outNeigh[u]) {
        if (!alive[v])
          continue;
        if (nextLvl > level[v])
          level[v] = nextLvl;
        if (--inDeg[v] == 0)
          queue.push_back(v);
      }
    }
    levelsValid = true;
  }

  // Exact ESSENT Graph.extPathExists: checks whether there exists a path of
  // length >= 2 from sourceSet to destSet whose first step leaves
  // sourceSet U destSet.
  bool extPathExists(ArrayRef<unsigned> sources,
                     const llvm::SmallDenseSet<unsigned, 8> &sourceSet,
                     const llvm::SmallDenseSet<unsigned, 8> &destSet,
                     unsigned maxDestLevel) const {
    if (++curStamp == 0) {
      std::fill(visitStamp.begin(), visitStamp.end(), 0);
      curStamp = 1;
    }
    llvm::SmallVector<unsigned, 32> queue;
    for (unsigned s : sources)
      visitStamp[s] = curStamp;

    for (unsigned s : sources) {
      if (levelsValid && level[s] + 1 >= maxDestLevel)
        continue;
      for (unsigned nxt : outNeigh[s]) {
        if (sourceSet.contains(nxt) || destSet.contains(nxt))
          continue;
        if (levelsValid && level[nxt] >= maxDestLevel)
          continue;
        if (visitStamp[nxt] != curStamp) {
          visitStamp[nxt] = curStamp;
          queue.push_back(nxt);
        }
      }
    }

    for (size_t head = 0; head < queue.size(); ++head) {
      unsigned cur = queue[head];
      for (unsigned nxt : outNeigh[cur]) {
        if (destSet.contains(nxt))
          return true;
        if (levelsValid && level[nxt] >= maxDestLevel)
          continue;
        if (visitStamp[nxt] != curStamp) {
          visitStamp[nxt] = curStamp;
          queue.push_back(nxt);
        }
      }
    }
    return false;
  }

  bool extPathExistsSingle(unsigned src, unsigned dst) const {
    if (levelsValid && level[src] + 1 >= level[dst])
      return false;
    llvm::SmallDenseSet<unsigned, 8> srcSet{src};
    llvm::SmallDenseSet<unsigned, 8> dstSet{dst};
    return extPathExists({src}, srcSet, dstSet,
                         levelsValid ? level[dst] : ~0u);
  }

  bool mergeIsAcyclicPair(unsigned u, unsigned v) const {
    return !extPathExistsSingle(u, v) && !extPathExistsSingle(v, u);
  }

  bool mergeIsAcyclicSet(ArrayRef<unsigned> ids) const {
    if (ids.size() == 2)
      return mergeIsAcyclicPair(ids[0], ids[1]);
    llvm::SmallDenseSet<unsigned, 8> all(ids.begin(), ids.end());
    for (unsigned s : ids) {
      all.erase(s);
      unsigned maxDestLvl = ~0u;
      if (levelsValid) {
        maxDestLvl = 0;
        for (unsigned d : all)
          maxDestLvl = std::max(maxDestLvl, level[d]);
      }
      llvm::SmallDenseSet<unsigned, 8> one{s};
      if (extPathExists({s}, one, all, maxDestLvl))
        return false;
      all.insert(s);
    }
    return true;
  }

  int numEdgesRemovedByMerge(unsigned a, unsigned b) const {
    int total = static_cast<int>(inNeigh[a].size() + inNeigh[b].size() +
                                 outNeigh[a].size() + outNeigh[b].size());
    int mergedIn = countUnionExcludingPair(inNeigh[a], inNeigh[b], a, b);
    int mergedOut = countUnionExcludingPair(outNeigh[a], outNeigh[b], a, b);
    return total - (mergedIn + mergedOut);
  }

  template <unsigned N>
  static void replaceGroupWithDest(llvm::SmallVector<unsigned, N> &adj,
                                   const llvm::SmallDenseSet<unsigned, 8> &inGroup,
                                   unsigned dest) {
    bool hasDest = false;
    size_t write = 0;
    for (size_t i = 0; i < adj.size(); ++i) {
      if (inGroup.contains(adj[i]))
        continue;
      if (adj[i] == dest)
        hasDest = true;
      adj[write++] = adj[i];
    }
    adj.resize(write);
    if (!hasDest) {
      auto pos = std::lower_bound(adj.begin(), adj.end(), dest);
      adj.insert(pos, dest);
    }
  }

  void mergeGroups(unsigned dest, ArrayRef<unsigned> sources) {
    llvm::SmallDenseSet<unsigned, 8> inGroup;
    inGroup.insert(dest);
    for (unsigned s : sources)
      inGroup.insert(s);

    // Absorb cost and wake set first: a merge that would blow a budget is
    // rejected by the caller through withinLimits(), never here.
    for (unsigned s : sources) {
      cost[dest] += cost[s];
      cost[s] = 0;
      wake[dest].append(wake[s]);
      wake[s].clear();
    }
    llvm::sort(wake[dest]);
    wake[dest].erase(std::unique(wake[dest].begin(), wake[dest].end()),
                     wake[dest].end());

    for (unsigned s : sources) {
      for (unsigned m : members[s]) {
        idToMergeId[m] = dest;
        members[dest].push_back(m);
      }
      members[s].clear();
      alive[s] = 0;
    }

    llvm::SmallVector<unsigned, 4> combinedIn;
    llvm::SmallVector<unsigned, 4> combinedOut;
    auto collectInto = [&](unsigned id) {
      for (unsigned p : inNeigh[id])
        if (!inGroup.contains(p))
          combinedIn.push_back(p);
      for (unsigned c : outNeigh[id])
        if (!inGroup.contains(c))
          combinedOut.push_back(c);
    };
    collectInto(dest);
    for (unsigned s : sources)
      collectInto(s);
    sortUnique(combinedIn);
    sortUnique(combinedOut);

    for (unsigned p : combinedIn)
      replaceGroupWithDest(outNeigh[p], inGroup, dest);
    for (unsigned c : combinedOut)
      replaceGroupWithDest(inNeigh[c], inGroup, dest);

    inNeigh[dest] = std::move(combinedIn);
    outNeigh[dest] = std::move(combinedOut);
    for (unsigned s : sources) {
      inNeigh[s].clear();
      outNeigh[s].clear();
    }

    if (hasForbidden) {
      llvm::SmallVector<unsigned, 2> combinedForb;
      auto collectForb = [&](unsigned id) {
        for (unsigned f : forbidden[id])
          if (!inGroup.contains(f))
            combinedForb.push_back(f);
      };
      collectForb(dest);
      for (unsigned s : sources)
        collectForb(s);
      sortUnique(combinedForb);
      for (unsigned f : combinedForb)
        replaceGroupWithDest(forbidden[f], inGroup, dest);
      forbidden[dest] = std::move(combinedForb);
      for (unsigned s : sources)
        forbidden[s].clear();
    }

    levelsValid = false;
  }

  bool performMergesIfPossible(
      ArrayRef<llvm::SmallVector<unsigned, 4>> mergesToConsider) {
    bool madeAny = false;
    for (const auto &req : mergesToConsider) {
      if (req.size() < 2)
        continue;
      bool allAlive = llvm::all_of(req, [&](unsigned id) {
        return alive[id] && !excluded[id];
      });
      if (!allAlive || hasForbiddenMerge(req))
        continue;
      if (!mergeIsAcyclicSet(req))
        continue;
      if (!withinLimits(req.front(), ArrayRef<unsigned>(req).drop_front()))
        continue;
      mergeGroups(req.front(), ArrayRef<unsigned>(req).drop_front());
      madeAny = true;
    }
    return madeAny;
  }

  llvm::SmallVector<unsigned> findSmallParts(unsigned cutoff) const {
    llvm::SmallVector<unsigned> result;
    for (unsigned id = 0; id < numRealNodes; ++id)
      if (alive[id] && !excluded[id] && members[id].size() < cutoff)
        result.push_back(id);
    return result;
  }

  // Stage 1: Exact MFFC coarsening in one reverse-topological pass O(V + E).
  // An op joins the MFFC of its fanouts when ALL of them are already in one
  // MFFC and the merged partition stays inside the cost / wake budgets; the
  // op otherwise seeds its own partition.  Without that check a cone whose
  // fanouts reconverge grows without bound and one partition can end up
  // reading most of the module's registers.
  void coarsenWithMFFCs() {
    std::vector<unsigned> mffc(numTotalNodes);
    std::iota(mffc.begin(), mffc.end(), 0);
    std::vector<llvm::SmallVector<unsigned, 4>> mffcMembers(numTotalNodes);
    // Running cost / wake of each MFFC root, for the budget check.
    std::vector<uint64_t> mffcCost(numTotalNodes, 0);
    std::vector<llvm::SmallVector<Operation *, 4>> mffcWake(numTotalNodes);

    // Visit order: reverse topological, so every fanout of an op is assigned
    // before the op itself.  Block order is *not* a topological order once
    // wire-mediated edges are added (a wire's driver may sit after its
    // reader); reading mffc[] of a not-yet-visited fanout would attach the op
    // to a root that is itself absorbed later, orphaning its members.
    std::vector<unsigned> visitOrder;
    visitOrder.reserve(numRealNodes);
    {
      std::vector<unsigned> inDeg(numTotalNodes, 0);
      for (unsigned u = 0; u < numTotalNodes; ++u)
        for (unsigned v : outNeigh[u])
          ++inDeg[v];
      // Kahn from sources; ties broken by ascending id so the order is
      // deterministic.
      std::vector<unsigned> topo;
      topo.reserve(numTotalNodes);
      std::vector<unsigned> ready;
      for (unsigned u = 0; u < numTotalNodes; ++u)
        if (inDeg[u] == 0)
          ready.push_back(u);
      std::make_heap(ready.begin(), ready.end(), std::greater<unsigned>());
      while (!ready.empty()) {
        std::pop_heap(ready.begin(), ready.end(), std::greater<unsigned>());
        unsigned u = ready.back();
        ready.pop_back();
        topo.push_back(u);
        for (unsigned v : outNeigh[u]) {
          if (--inDeg[v] == 0) {
            ready.push_back(v);
            std::push_heap(ready.begin(), ready.end(), std::greater<unsigned>());
          }
        }
      }
      // topo is a topological order of the whole graph (ext nodes included).
      visitOrder.assign(topo.rbegin(), topo.rend());
    }

    for (unsigned idx : visitOrder) {
      if (idx >= numRealNodes)
        continue;
      unsigned chosen = idx;
      if (!outNeigh[idx].empty()) {
        unsigned first = mffc[outNeigh[idx].front()];
        bool same = !excluded[first];
        for (unsigned v : outNeigh[idx]) {
          if (excluded[v] || mffc[v] != first) {
            same = false;
            break;
          }
        }
        if (same && hasForbidden) {
          for (unsigned mem : mffcMembers[first]) {
            if (isForbiddenPair(idx, mem)) {
              same = false;
              break;
            }
          }
        }
        if (same && (limits.maxCost || limits.maxWake)) {
          if (limits.maxCost &&
              mffcCost[first] + cost[idx] > limits.maxCost) {
            same = false;
          } else if (limits.maxWake) {
            // count distinct wake sources of first ∪ {idx}
            llvm::SmallVector<Operation *, 8> srcs(mffcWake[first].begin(),
                                                   mffcWake[first].end());
            srcs.append(wake[idx]);
            llvm::sort(srcs);
            srcs.erase(std::unique(srcs.begin(), srcs.end()), srcs.end());
            if (srcs.size() > limits.maxWake)
              same = false;
          }
        }
        if (same)
          chosen = first;
      }
      mffc[idx] = chosen;
      mffcMembers[chosen].push_back(idx);
      mffcCost[chosen] += cost[idx];
      mffcWake[chosen].append(wake[idx]);
    }

    // Apply initial MFFC assignments as contracted graph.
    std::vector<llvm::SmallVector<unsigned, 4>> newIn(numTotalNodes);
    std::vector<llvm::SmallVector<unsigned, 4>> newOut(numTotalNodes);
    for (unsigned i = 0; i < numRealNodes; ++i) {
      idToMergeId[i] = mffc[i];
      alive[i] = (mffc[i] == i) ? 1 : 0;
      members[i] = std::move(mffcMembers[i]);
      cost[i] = mffcCost[i];
      wake[i] = std::move(mffcWake[i]);
      llvm::sort(wake[i]);
      wake[i].erase(std::unique(wake[i].begin(), wake[i].end()),
                    wake[i].end());
    }
    for (unsigned u = 0; u < numTotalNodes; ++u) {
      unsigned mu = idToMergeId[u];
      for (unsigned v : outNeigh[u]) {
        unsigned mv = idToMergeId[v];
        if (mu != mv) {
          newOut[mu].push_back(mv);
          newIn[mv].push_back(mu);
        }
      }
    }
    for (unsigned i = 0; i < numTotalNodes; ++i) {
      sortUnique(newIn[i]);
      sortUnique(newOut[i]);
    }
    inNeigh = std::move(newIn);
    outNeigh = std::move(newOut);

    if (hasForbidden) {
      std::vector<llvm::SmallVector<unsigned, 2>> newForb(numTotalNodes);
      for (unsigned u = 0; u < numTotalNodes; ++u) {
        unsigned mu = idToMergeId[u];
        for (unsigned v : forbidden[u]) {
          unsigned mv = idToMergeId[v];
          if (mu != mv)
            newForb[mu].push_back(mv);
        }
      }
      for (unsigned i = 0; i < numTotalNodes; ++i)
        sortUnique(newForb[i]);
      forbidden = std::move(newForb);
    }
    levelsValid = false;
  }

  // Stage 2: Merge single-input small partitions into their sole parent.
  void mergeSingleInputPartsIntoParents(unsigned smallPartCutoff) {
    while (true) {
      auto smallParts = findSmallParts(smallPartCutoff);
      llvm::SmallVector<unsigned> singleInputIDs;
      llvm::DenseSet<unsigned> singleInputParents;
      for (unsigned id : smallParts) {
        if (inNeigh[id].size() == 1) {
          singleInputIDs.push_back(id);
          singleInputParents.insert(inNeigh[id].front());
        }
      }
      bool mergedAny = false;
      for (unsigned childID : singleInputIDs) {
        if (singleInputParents.contains(childID))
          continue;
        unsigned parentID = inNeigh[childID].front();
        if (!alive[parentID] || excluded[parentID] ||
            isForbiddenPair(parentID, childID) ||
            !withinLimits(parentID, {childID}))
          continue;
        mergeGroups(parentID, {childID});
        mergedAny = true;
      }
      if (!mergedAny)
        break;
    }
  }

  // Stage 3: Merge small siblings that share the exact same input set.
  void mergeSmallSiblings(unsigned smallPartCutoff) {
    while (true) {
      auto smallParts = findSmallParts(smallPartCutoff);
      std::map<llvm::SmallVector<unsigned, 4>, llvm::SmallVector<unsigned, 4>>
          inputsToSiblings;
      for (unsigned id : smallParts)
        inputsToSiblings[inNeigh[id]].push_back(id);

      llvm::SmallVector<llvm::SmallVector<unsigned, 4>> mergesToConsider;
      for (auto &[inputs, sibs] : inputsToSiblings) {
        if (sibs.size() > 1)
          mergesToConsider.push_back(std::move(sibs));
      }
      if (!performMergesIfPossible(mergesToConsider))
        break;
    }
  }

  // Stages 4 & 6: Merge small parts with highest input-overlap acyclic sibling.
  void mergeSmallParts(unsigned smallPartCutoff, double mergeThreshold) {
    while (true) {
      recomputeLevels();
      auto smallParts = findSmallParts(smallPartCutoff);
      llvm::SmallVector<llvm::SmallVector<unsigned, 4>> mergesToConsider;
      llvm::SmallVector<unsigned, 16> siblings;
      llvm::SmallVector<std::pair<double, unsigned>, 16> scored;

      for (unsigned id : smallParts) {
        if (inNeigh[id].empty())
          continue;
        const double numInputs = static_cast<double>(inNeigh[id].size());
        siblings.clear();
        for (unsigned p : inNeigh[id])
          for (unsigned sib : outNeigh[p])
            if (sib < id && alive[sib] && !excluded[sib])
              siblings.push_back(sib);
        sortUnique(siblings);

        scored.clear();
        for (unsigned sibID : siblings) {
          unsigned shared = countIntersectionSorted(inNeigh[sibID], inNeigh[id]);
          double score = static_cast<double>(shared) / numInputs;
          if (score >= mergeThreshold)
            scored.emplace_back(score, sibID);
        }
        llvm::sort(scored, [](const auto &a, const auto &b) {
          if (a.first != b.first)
            return a.first > b.first;
          return a.second < b.second;
        });

        for (auto [score, sibID] : scored) {
          if (!isForbiddenPair(sibID, id) && mergeIsAcyclicPair(sibID, id)) {
            mergesToConsider.push_back({sibID, id});
            break;
          }
        }
      }

      if (!performMergesIfPossible(mergesToConsider))
        break;
    }
  }

  // Stage 5: Merge remaining small parts downward into the child that removes
  // the most edges while preserving acyclicity.
  void mergeSmallPartsDown(unsigned smallPartCutoff) {
    while (true) {
      recomputeLevels();
      auto smallParts = findSmallParts(smallPartCutoff);
      llvm::SmallVector<llvm::SmallVector<unsigned, 4>> mergesToConsider;

      for (unsigned id : smallParts) {
        bool found = false;
        int bestRemoved = 0;
        unsigned bestChild = 0;
        for (unsigned childID : outNeigh[id]) {
          if (!alive[childID] || excluded[childID] ||
              isForbiddenPair(id, childID))
            continue;
          // id -> childID is a direct edge in a DAG, so childID cannot reach id;
          // only an indirect path id -> ... -> childID would create a cycle.
          if (extPathExistsSingle(id, childID))
            continue;
          int removed = numEdgesRemovedByMerge(id, childID);
          if (!found || removed > bestRemoved ||
              (removed == bestRemoved && childID > bestChild)) {
            found = true;
            bestRemoved = removed;
            bestChild = childID;
          }
        }
        if (found)
          mergesToConsider.push_back({id, bestChild});
      }

      if (!performMergesIfPossible(mergesToConsider))
        break;
    }
  }
};

static void splitRunEssent(ArrayRef<Operation *> run, Operation *end,
                           llvm::DenseSet<Operation *> &cuts,
                           const FuseCombEssentOptions &options,
                           StringRef statsFor) {
  if (run.size() < 2)
    return;
  latchPolledInputs(run);

  llvm::SmallVector<Operation *> constOps;
  llvm::SmallVector<Operation *> realOps;
  realOps.reserve(run.size());
  for (Operation *op : run) {
    if (isa<pyc::ConstantOp>(op))
      constOps.push_back(op);
    else
      realOps.push_back(op);
  }
  if (realOps.size() < 2)
    return;

  llvm::DenseMap<Operation *, unsigned> opToNode;
  opToNode.reserve(realOps.size());
  for (auto [i, op] : llvm::enumerate(realOps))
    opToNode[op] = static_cast<unsigned>(i);

  EssentAcyclicPartitioner::Limits limits;
  limits.maxCost = options.maxCost;
  limits.maxWake = options.maxWake;
  EssentAcyclicPartitioner partitioner(realOps, opToNode, limits);
  partitioner.partition(options.smallPartCutoff);
  auto topoParts = partitioner.topoSortPartitions();

  if (!statsFor.empty())
    partitioner.printStats(statsFor, realOps, topoParts);

  for (Operation *c : constOps)
    c->moveBefore(end);

  size_t placed = 0;
  for (unsigned partId : topoParts) {
    auto &mems = partitioner.getMembers(partId);
    llvm::sort(mems);
    for (auto [i, opIdx] : llvm::enumerate(mems)) {
      Operation *op = realOps[opIdx];
      op->moveBefore(end);
      if (i == 0)
        cuts.insert(op);
      ++placed;
    }
  }
  // Layout must cover every real op exactly once; a miss here means a merge
  // stage dropped or duplicated members (seen once with block-order-dependent
  // MFFC visits, see coarsenWithMFFCs).  Diagnose rather than silently
  // producing an IR that fails SSA dominance downstream.
  if (placed != realOps.size()) {
    llvm::DenseMap<Operation *, unsigned> cover;
    for (unsigned partId : topoParts)
      for (unsigned opIdx : partitioner.getMembers(partId))
        ++cover[realOps[opIdx]];
    unsigned twice = 0, none = 0;
    for (Operation *op : realOps) {
      auto it = cover.find(op);
      if (it == cover.end()) {
        ++none;
        if (none <= 4)
          op->emitWarning("fuse-comb essent: op covered by no partition");
      } else if (it->second > 1) {
        ++twice;
        if (twice <= 4)
          op->emitWarning("fuse-comb essent: op covered by ")
              << it->second << " partitions";
      }
    }
    llvm::errs() << "[fuse-comb] essent layout anomaly: " << realOps.size()
                 << " ops, " << placed << " placements, " << topoParts.size()
                 << " partitions; uncovered=" << none << " multi-covered="
                 << twice << "\n";
  }
}

static llvm::DenseSet<Operation *> splitRuns(Block &block,
                                             const FuseCombOptions &options,
                                             StringRef essentStatsFor) {
  llvm::DenseSet<Operation *> cuts;
  llvm::SmallVector<Operation *> run;
  for (Operation &op : llvm::make_early_inc_range(block)) {
    if (isFusableCombOp(&op)) {
      run.push_back(&op);
      continue;
    }
    if (options.partition == FuseCombPartition::Gsim)
      splitRunGsim(run, &op, cuts, options.gsim);
    else if (options.partition == FuseCombPartition::Essent)
      splitRunEssent(run, &op, cuts, options.essent, essentStatsFor);
    else
      splitRun(run, &op, cuts);
    run.clear();
  }
  return cuts;
}

struct FuseCombPass : public PassWrapper<FuseCombPass, OperationPass<func::FuncOp>> {
  MLIR_DEFINE_EXPLICIT_INTERNAL_INLINE_TYPE_ID(FuseCombPass)

  FuseCombPass() = default;
  FuseCombPass(const FuseCombPass &other) : PassWrapper(other) {}
  FuseCombPass(FuseCombOptions options) {
    partitionModeOption =
        std::string(fuseCombPartitionName(options.partition));
    maxSupernodeSizeOption = options.gsim.maxSupernodeSize;
    smallPartCutoffOption = options.essent.smallPartCutoff;
    essentMaxCostOption = options.essent.maxCost;
    essentMaxWakeOption = options.essent.maxWake;
    partitionStatsOption = options.essent.stats;
  }

  StringRef getArgument() const override { return "pyc-fuse-comb"; }
  StringRef getDescription() const override {
    return "Fuse consecutive pyc combinational ops into codegen-friendly pyc.comb regions";
  }

  Option<std::string> partitionModeOption{
      *this, "partition-mode",
      llvm::cl::desc("Comb run partitioning mode: signature | gsim | essent"),
      llvm::cl::init(std::string(fuseCombPartitionName(
          FuseCombOptions{}.partition)))};
  Option<unsigned> maxSupernodeSizeOption{
      *this, "max-supernode-size",
      llvm::cl::desc("Maximum ops per supernode in gsim partitioning"),
      llvm::cl::init(FuseCombGsimOptions{}.maxSupernodeSize)};
  Option<unsigned> smallPartCutoffOption{
      *this, "small-part-cutoff",
      llvm::cl::desc("ESSENT small partition cutoff size"),
      llvm::cl::init(FuseCombEssentOptions{}.smallPartCutoff)};
  Option<unsigned long long> essentMaxCostOption{
      *this, "essent-max-cost",
      llvm::cl::desc("ESSENT: upper bound on the host cost (bit-weighted) of "
                     "one partition; 0 = unlimited"),
      llvm::cl::init(FuseCombEssentOptions{}.maxCost)};
  Option<unsigned> essentMaxWakeOption{
      *this, "essent-max-wake",
      llvm::cl::desc("ESSENT: upper bound on the number of distinct state "
                     "sources (registers / instances) one partition may read; "
                     "0 = unlimited"),
      llvm::cl::init(FuseCombEssentOptions{}.maxWake)};
  Option<bool> partitionStatsOption{
      *this, "partition-stats",
      llvm::cl::desc("Print per-function partition counts, max cost and max "
                     "wake-set size to stderr"),
      llvm::cl::init(FuseCombEssentOptions{}.stats)};

  void runOnOperation() override {
    func::FuncOp f = getOperation();
    FuseCombOptions options;
    if (std::optional<FuseCombPartition> partition =
            parseFuseCombPartition(partitionModeOption))
      options.partition = *partition;
    else {
      InFlightDiagnostic error =
          f.emitError("invalid pyc-fuse-comb partition-mode '")
          << partitionModeOption << "' (expected ";
      llvm::interleaveComma(fuseCombPartitions, error,
                            [&](const auto &entry) {
                              error << "'" << entry.first << "'";
                            });
      error << ")";
      signalPassFailure();
      return;
    }
    options.gsim.maxSupernodeSize = maxSupernodeSizeOption;
    options.essent.smallPartCutoff = smallPartCutoffOption;
    options.essent.maxCost = essentMaxCostOption;
    options.essent.maxWake = essentMaxWakeOption;
    options.essent.stats = partitionStatsOption;
    if (options.partition == FuseCombPartition::Gsim &&
        options.gsim.maxSupernodeSize == 0) {
      f.emitError("pyc-fuse-comb max-supernode-size must be positive");
      signalPassFailure();
      return;
    }
    EssentAcyclicPartitioner::Limits limits;
    limits.maxCost = essentMaxCostOption;
    limits.maxWake = essentMaxWakeOption;
    if (auto structural = f->getAttrOfType<StringAttr>("pyc.emit.structural")) {
      llvm::StringRef v = structural.getValue();
      if (v.equals_insensitive("true") || v == "1")
        return;
    }
    for (Block &b : f.getBody()) {
      detachObservationAttrs(b);
      hoistSources(b);
      fuseBlock(b, splitRuns(b, options,
                             options.essent.stats ? f.getName() : ""));
    }
  }

  void fuseBlock(Block &block, const llvm::DenseSet<Operation *> &cuts) {
    llvm::SmallVector<Operation *> run;
    llvm::DenseSet<Operation *> inRun;

    auto flushRun = [&]() {
      if (!llvm::all_of(run, [](Operation *op) { return isa<pyc::ConstantOp>(op); }))
        fuseRun(run);
      run.clear();
      inRun.clear();
    };

    // A comb body computes into locals and publishes at the end, so the wire
    // member it reads still holds the pre-pass value.  An op reading a wire
    // that an earlier op of the run drives must start a new run, which does
    // publish that value first.
    auto readsWireDrivenInRun = [&](Operation *op) {
      for (Value v : op->getOperands()) {
        if (!v.getDefiningOp<pyc::WireOp>())
          continue;
        for (OpOperand &use : v.getUses()) {
          auto assign = dyn_cast<pyc::AssignOp>(use.getOwner());
          if (assign && use.getOperandNumber() == 0 &&
              inRun.contains(assign.getSrc().getDefiningOp()))
            return true;
        }
      }
      return false;
    };

    for (Operation &op : llvm::make_early_inc_range(block)) {
      if (isFusableCombOp(&op)) {
        if (cuts.contains(&op) || readsWireDrivenInRun(&op))
          flushRun();
        run.push_back(&op);
        inRun.insert(&op);
        continue;
      }
      flushRun();
    }
    flushRun();
  }

  void fuseRun(ArrayRef<Operation *> run) {
    llvm::DenseSet<Operation *> runSet;
    runSet.reserve(run.size());
    for (Operation *op : run)
      runSet.insert(op);

    // Live-outs: results that are used by an op outside the run.
    llvm::SmallVector<Value> outputs;
    llvm::DenseSet<Value> outputSet;
    for (Operation *op : run) {
      for (Value r : op->getResults()) {
        bool usedOutside = false;
        for (OpOperand &use : r.getUses()) {
          if (!runSet.contains(use.getOwner())) {
            usedOutside = true;
            break;
          }
        }
        if (usedOutside && outputSet.insert(r).second)
          outputs.push_back(r);
      }
    }

    // Promote any pyc.lazy_probe_wires host in the run to a live-out so
    // its wired result survives as a comb output. Observation demand
    // hangs the attribute on the alias-stripped producer (see
    // findWireHost in ApplyObservationDemandPass), so a named alias that
    // is the live-out, or a mid-pipeline named op consumed only by other
    // fused ops, would otherwise be cloned into the pyc.comb body and
    // become invisible to the emitter (which skips ops inside pyc.comb).
    for (Operation *op : run) {
      auto wires = op->getAttrOfType<ArrayAttr>("pyc.lazy_probe_wires");
      if (!wires)
        continue;
      for (Attribute item : wires) {
        auto dict = dyn_cast<DictionaryAttr>(item);
        if (!dict)
          continue;
        auto resultAttr = dict.getAs<IntegerAttr>("result");
        const unsigned srcResult =
            resultAttr ? static_cast<unsigned>(resultAttr.getInt()) : 0;
        if (srcResult >= op->getNumResults())
          continue;
        Value r = op->getResult(srcResult);
        if (outputSet.insert(r).second)
          outputs.push_back(r);
      }
    }

    if (outputs.empty())
      return;

    // External inputs: operands that are not defined by an op in the run.
    // Plain constants are cloned in instead, so the body keeps literals.
    llvm::SmallVector<Value> inputs;
    llvm::DenseSet<Value> seenInputs;
    llvm::SetVector<Operation *> consts;
    for (Operation *op : run) {
      for (Value v : op->getOperands()) {
        if (Operation *def = v.getDefiningOp()) {
          if (runSet.contains(def))
            continue;
          if (isa<pyc::ConstantOp>(def) && isFusableCombOp(def)) {
            consts.insert(def);
            continue;
          }
        }
        if (seenInputs.insert(v).second)
          inputs.push_back(v);
      }
    }

    llvm::SmallVector<Type> outTypes;
    outTypes.reserve(outputs.size());
    for (Value v : outputs)
      outTypes.push_back(v.getType());

    OpBuilder builder(run.front());
    auto comb = builder.create<pyc::CombOp>(run.front()->getLoc(), outTypes, inputs);

    // Build a single-block region and clone ops into it.
    Region &region = comb.getBody();
    Block *body = new Block();
    region.push_back(body);
    for (Value in : inputs)
      body->addArgument(in.getType(), comb.getLoc());

    IRMapping mapping;
    for (auto [i, in] : llvm::enumerate(inputs))
      mapping.map(in, body->getArgument(i));

    builder.setInsertionPointToStart(body);
    for (Operation *op : llvm::concat<Operation *const>(consts.getArrayRef(), run)) {
      Operation *cloned = builder.clone(*op, mapping);
      for (auto [oldRes, newRes] : llvm::zip(op->getResults(), cloned->getResults()))
        mapping.map(oldRes, newRes);
    }

    llvm::SmallVector<Value> yieldVals;
    yieldVals.reserve(outputs.size());
    for (Value out : outputs)
      yieldVals.push_back(mapping.lookup(out));
    builder.create<pyc::YieldOp>(comb.getLoc(), yieldVals);

    // Keep undeclared combinational names lookupable after fusion: they
    // register as addWire of this comb result, not a second named copy.
    SmallVector<Attribute> lazyWires;
    auto copyLazyWires = [&](Value out, int64_t combResult) {
      Operation *def = out.getDefiningOp();
      if (!def)
        return;
      auto wires = def->getAttrOfType<ArrayAttr>("pyc.lazy_probe_wires");
      if (!wires)
        return;
      unsigned outResult = 0;
      if (auto res = dyn_cast<OpResult>(out))
        outResult = res.getResultNumber();
      for (Attribute item : wires) {
        auto dict = dyn_cast<DictionaryAttr>(item);
        if (!dict)
          continue;
        auto resultAttr = dict.getAs<IntegerAttr>("result");
        const unsigned srcResult =
            resultAttr ? static_cast<unsigned>(resultAttr.getInt()) : 0;
        if (srcResult != outResult)
          continue;
        NamedAttrList fields;
        if (auto name = dict.getAs<StringAttr>("name"))
          fields.set("name", name);
        if (auto width = dict.getAs<IntegerAttr>("width"))
          fields.set("width", width);
        fields.set("result", builder.getI64IntegerAttr(combResult));
        lazyWires.push_back(DictionaryAttr::get(def->getContext(), fields));
      }
    };
    for (auto [i, out] : llvm::enumerate(outputs))
      copyLazyWires(out, static_cast<int64_t>(i));
    if (!lazyWires.empty())
      comb->setAttr("pyc.lazy_probe_wires",
                    ArrayAttr::get(comb.getContext(), lazyWires));

    // Replace uses outside the run with comb results.
    for (auto [out, res] : llvm::zip(outputs, comb.getResults())) {
      out.replaceUsesWithIf(res, [&](OpOperand &use) { return !runSet.contains(use.getOwner()); });
    }

    for (Operation *op : llvm::reverse(run))
      op->erase();
  }
};

} // namespace

llvm::StringRef fuseCombPartitionName(FuseCombPartition partition) {
  for (const auto &[name, value] : fuseCombPartitions)
    if (value == partition)
      return name;
  llvm_unreachable("unknown fuse-comb partition");
}

std::optional<FuseCombPartition> parseFuseCombPartition(llvm::StringRef name) {
  for (const auto &[key, value] : fuseCombPartitions)
    if (name == key)
      return value;
  return std::nullopt;
}

std::unique_ptr<mlir::Pass> createFuseCombPass(FuseCombOptions options) {
  return std::make_unique<FuseCombPass>(options);
}

static PassRegistration<FuseCombPass> pass;

} // namespace pyc
