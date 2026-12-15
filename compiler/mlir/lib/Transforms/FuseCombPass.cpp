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

#include <algorithm>
#include <cassert>
#include <cstdint>
#include <map>
#include <numeric>
#include <string>
#include <vector>

using namespace mlir;

namespace pyc {
namespace {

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

// ESSENT-style acyclic DAG partitioner (MFFC coarsening + single-input /
// sibling / overlap / downward small-part merges + topological ordering).
// External inputs (ports, state sources, polled-input latches) are represented
// as excluded virtual source nodes so input-set similarity and degree metrics
// reflect real shared dependencies without ever merging external values.
class EssentAcyclicPartitioner {
public:
  EssentAcyclicPartitioner(ArrayRef<Operation *> realOps,
                           const llvm::DenseMap<Operation *, unsigned> &opToNode)
      : numRealNodes(static_cast<unsigned>(realOps.size())) {
    llvm::DenseMap<Value, unsigned> extInputToNode;
    auto getOrAddExt = [&](Value v) -> unsigned {
      auto [it, inserted] =
          extInputToNode.try_emplace(v, numRealNodes + extInputToNode.size());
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
        if (def && isa<pyc::WireOp>(def)) {
          for (OpOperand &use : val.getUses()) {
            auto assign = dyn_cast<pyc::AssignOp>(use.getOwner());
            if (!assign || use.getOperandNumber() != 0)
              continue;
            auto srcIt = opToNode.find(assign.getSrc().getDefiningOp());
            if (srcIt == opToNode.end() || srcIt->second == v)
              continue;
            unsigned u = srcIt->second;
            if (u < v)
              rawEdges.emplace_back(u, v);
            rawForbidden.emplace_back(u, v);
          }
        }
      }
    }

    numTotalNodes = numRealNodes + static_cast<unsigned>(extInputToNode.size());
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
    assert(order.size() == liveRealParts &&
           "ESSENT partitioned graph must remain acyclic");
    return order;
  }

  llvm::SmallVector<unsigned, 4> &getMembers(unsigned partId) {
    return members[partId];
  }

private:
  unsigned numRealNodes = 0;
  unsigned numTotalNodes = 0;
  bool hasForbidden = false;
  mutable bool levelsValid = false;

  std::vector<llvm::SmallVector<unsigned, 4>> inNeigh;
  std::vector<llvm::SmallVector<unsigned, 4>> outNeigh;
  std::vector<llvm::SmallVector<unsigned, 2>> forbidden;
  std::vector<unsigned> idToMergeId;
  std::vector<llvm::SmallVector<unsigned, 4>> members;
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
  void coarsenWithMFFCs() {
    std::vector<unsigned> mffc(numTotalNodes);
    std::iota(mffc.begin(), mffc.end(), 0);
    std::vector<llvm::SmallVector<unsigned, 4>> mffcMembers(numTotalNodes);

    for (unsigned idx = numRealNodes; idx-- > 0;) {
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
        if (same)
          chosen = first;
      }
      mffc[idx] = chosen;
      mffcMembers[chosen].push_back(idx);
    }

    // Apply initial MFFC assignments as contracted graph.
    std::vector<llvm::SmallVector<unsigned, 4>> newIn(numTotalNodes);
    std::vector<llvm::SmallVector<unsigned, 4>> newOut(numTotalNodes);
    for (unsigned i = 0; i < numRealNodes; ++i) {
      idToMergeId[i] = mffc[i];
      alive[i] = (mffc[i] == i) ? 1 : 0;
      members[i] = std::move(mffcMembers[i]);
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
            isForbiddenPair(parentID, childID))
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
                           unsigned smallPartCutoff) {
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

  EssentAcyclicPartitioner partitioner(realOps, opToNode);
  partitioner.partition(smallPartCutoff);
  auto topoParts = partitioner.topoSortPartitions();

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
  assert(placed == realOps.size() &&
         "ESSENT partitioning must cover every real op exactly once");
}

static llvm::DenseSet<Operation *> splitRuns(Block &block, bool useEssent,
                                             unsigned smallPartCutoff) {
  llvm::DenseSet<Operation *> cuts;
  llvm::SmallVector<Operation *> run;
  for (Operation &op : llvm::make_early_inc_range(block)) {
    if (isFusableCombOp(&op)) {
      run.push_back(&op);
      continue;
    }
    if (useEssent)
      splitRunEssent(run, &op, cuts, smallPartCutoff);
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
  FuseCombPass(std::string partitionMode, unsigned smallPartCutoff) {
    partitionModeOption = std::move(partitionMode);
    smallPartCutoffOption = smallPartCutoff;
  }

  StringRef getArgument() const override { return "pyc-fuse-comb"; }
  StringRef getDescription() const override {
    return "Fuse consecutive pyc combinational ops into codegen-friendly pyc.comb regions";
  }

  Option<std::string> partitionModeOption{
      *this, "partition-mode",
      llvm::cl::desc("Comb run partitioning mode: signature | essent"),
      llvm::cl::init("signature")};
  Option<unsigned> smallPartCutoffOption{
      *this, "small-part-cutoff",
      llvm::cl::desc("ESSENT small partition cutoff size"),
      llvm::cl::init(20)};

  void runOnOperation() override {
    func::FuncOp f = getOperation();
    bool useEssent = false;
    if (partitionModeOption == "essent") {
      useEssent = true;
    } else if (partitionModeOption != "signature") {
      f.emitError("invalid pyc-fuse-comb partition-mode '")
          << partitionModeOption << "' (expected 'signature' or 'essent')";
      signalPassFailure();
      return;
    }
    if (auto structural = f->getAttrOfType<StringAttr>("pyc.emit.structural")) {
      llvm::StringRef v = structural.getValue();
      if (v.equals_insensitive("true") || v == "1")
        return;
    }
    for (Block &b : f.getBody()) {
      detachObservationAttrs(b);
      hoistSources(b);
      fuseBlock(b, splitRuns(b, useEssent, smallPartCutoffOption));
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

std::unique_ptr<mlir::Pass> createFuseCombPass(std::string partitionMode,
                                               unsigned smallPartCutoff) {
  return std::make_unique<FuseCombPass>(std::move(partitionMode),
                                        smallPartCutoff);
}

static PassRegistration<FuseCombPass> pass;

} // namespace pyc
