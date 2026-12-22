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

#include <functional>
#include <map>
#include <numeric>
#include <optional>
#include <queue>

using namespace mlir;

namespace pyc {
namespace {

static constexpr std::pair<llvm::StringLiteral, FuseCombPartition>
    fuseCombPartitions[] = {
        {"signature", FuseCombPartition::Signature},
        {"gsim", FuseCombPartition::Gsim},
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

static llvm::DenseSet<Operation *> splitRuns(Block &block,
                                             const FuseCombOptions &options) {
  llvm::DenseSet<Operation *> cuts;
  llvm::SmallVector<Operation *> run;
  for (Operation &op : llvm::make_early_inc_range(block)) {
    if (isFusableCombOp(&op)) {
      run.push_back(&op);
      continue;
    }
    if (options.partition == FuseCombPartition::Gsim)
      splitRunGsim(run, &op, cuts, options.gsim);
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
  }

  StringRef getArgument() const override { return "pyc-fuse-comb"; }
  StringRef getDescription() const override {
    return "Fuse consecutive pyc combinational ops into codegen-friendly pyc.comb regions";
  }

  Option<std::string> partitionModeOption{
      *this, "partition-mode",
      llvm::cl::desc("Comb run partitioning mode: signature | gsim"),
      llvm::cl::init(std::string(fuseCombPartitionName(
          FuseCombOptions{}.partition)))};
  Option<unsigned> maxSupernodeSizeOption{
      *this, "max-supernode-size",
      llvm::cl::desc("Maximum ops per supernode in gsim partitioning"),
      llvm::cl::init(FuseCombGsimOptions{}.maxSupernodeSize)};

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
    if (options.partition == FuseCombPartition::Gsim &&
        options.gsim.maxSupernodeSize == 0) {
      f.emitError("pyc-fuse-comb max-supernode-size must be positive");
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
      fuseBlock(b, splitRuns(b, options));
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
