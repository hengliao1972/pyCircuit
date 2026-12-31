#include "CppEmitterImpl.h"

using namespace mlir;

namespace pyc {
namespace cpp_emit {

LogicalResult CppFuncEmitter::emitEvalCombPass() {
  // Emit fused comb helpers. Indices match body order (same as placement).
  for (auto [i, comb] : llvm::enumerate(combs)) {
    if (failed(emitCombMethod(comb, os, nt, static_cast<unsigned>(i), opts,
                              *schedule, combIndex, &delayLoopLines,
                              &laneMarkTable, f.getSymName())))
      return failure();
  }

  auto topoOrder = [&](bool includePrims, llvm::SmallVector<Operation *> &ordered) -> bool {
    ordered.clear();

    llvm::SmallVector<Operation *> nodes;
    llvm::SmallVector<std::string> nodeKey;
    llvm::DenseMap<Operation *, unsigned> nodeIndex;

    auto shouldInclude = [&](Operation &op) -> bool {
      if (isa<func::ReturnOp>(op) || isa<pyc::WireOp>(op) || isa<pyc::RegOp>(op) ||
          isa<pyc::DelayLineOp>(op) || isa<pyc::SyncMemNMOp>(op) || isa<pyc::CdcSyncOp>(op))
        return false;
      if (!includePrims &&
          (isa<pyc::FifoOp>(op) || isa<pyc::AsyncFifoOp>(op) || isa<pyc::AsyncMemNMOp>(op) || isa<pyc::InstanceOp>(op)))
        return false;
      return true;
    };

    for (Operation &op : top) {
      if (!shouldInclude(op))
        continue;
      unsigned idx = static_cast<unsigned>(nodes.size());
      nodes.push_back(&op);
      nodeIndex.try_emplace(&op, idx);

      std::string k;
      if (op.getNumResults() > 0) {
        auto scheduleIt = schedule->valueToNode.find(op.getResult(0));
        if (scheduleIt != schedule->valueToNode.end()) {
          uint64_t slot = schedule->nodes[scheduleIt->second].slot;
          k = "schedule_" + llvm::utostr(slot);
        }
      }
      if (k.empty()) {
        if (auto a = dyn_cast<pyc::AssignOp>(op))
          k = nt.get(a.getDst());
        else if (op.getNumResults() > 0)
          k = nt.get(op.getResult(0));
        else
          k = sanitizeId(op.getName().getStringRef()) + "_" +
              std::to_string(idx);
      }
      nodeKey.push_back(std::move(k));
    }

    llvm::DenseMap<Value, unsigned> valueProducer;
    llvm::DenseMap<Value, unsigned> wireAssign;
    llvm::DenseMap<Value, unsigned> wireAssignCount;

    for (auto [idx, op] : llvm::enumerate(nodes)) {
      for (Value r : op->getResults())
        valueProducer.try_emplace(r, static_cast<unsigned>(idx));

      if (auto a = dyn_cast<pyc::AssignOp>(*op)) {
        Value dst = a.getDst();
        unsigned &cnt = wireAssignCount[dst];
        cnt++;
        if (cnt == 1)
          wireAssign[dst] = static_cast<unsigned>(idx);
      }
    }

    // Multiple drivers to the same wire are not supported by the topo scheduler
    // (imperative evaluation becomes ambiguous); fall back to bounded fixpoint.
    for (auto &it : wireAssignCount) {
      if (it.second > 1)
        return false;
    }
    for (auto &it : wireAssign)
      valueProducer[it.first] = it.second;

    llvm::SmallVector<llvm::SmallVector<unsigned>> succ(nodes.size());
    llvm::SmallVector<unsigned> indeg(nodes.size(), 0);

    for (auto it : llvm::enumerate(nodes)) {
      unsigned idx = it.index();
      Operation *op = it.value();

      llvm::SmallSet<unsigned, 8> deps;
      auto addDep = [&](Value v) {
        auto it = valueProducer.find(v);
        if (it == valueProducer.end())
          return;
        unsigned p = it->second;
        if (p == idx)
          return;
        deps.insert(p);
      };

      if (auto a = dyn_cast<pyc::AssignOp>(*op)) {
        addDep(a.getSrc());
      } else {
        for (Value v : op->getOperands())
          addDep(v);
      }

      indeg[idx] = static_cast<unsigned>(deps.size());
      for (unsigned p : deps)
        succ[p].push_back(static_cast<unsigned>(idx));
    }

    auto cmp = [&](unsigned a, unsigned b) { return nodeKey[a] > nodeKey[b]; };
    std::vector<unsigned> heap;
    heap.reserve(nodes.size());
    for (unsigned i = 0; i < nodes.size(); ++i)
      if (indeg[i] == 0)
        heap.push_back(i);
    std::make_heap(heap.begin(), heap.end(), cmp);

    llvm::SmallVector<unsigned> out;
    out.reserve(nodes.size());
    while (!heap.empty()) {
      std::pop_heap(heap.begin(), heap.end(), cmp);
      unsigned n = heap.back();
      heap.pop_back();
      out.push_back(n);
      for (unsigned s : succ[n]) {
        if (--indeg[s] == 0) {
          heap.push_back(s);
          std::push_heap(heap.begin(), heap.end(), cmp);
        }
      }
    }

    if (out.size() != nodes.size())
      return false;

    for (unsigned idx : out)
      ordered.push_back(nodes[idx]);
    return true;
  };

  hasFullTopo = topoOrder(/*includePrims=*/true, fullOrdered);

  // eval_comb_pass(): evaluate all combinational ops/assigns.
  //
  // Note: The IR is allowed to have "late" pyc.assign ops (e.g. queue wrappers
  // that defer wiring). To keep C++ simulation correct, eval() runs a small
  // fixed-point iteration that alternates comb evaluation and primitive eval.
  //
  // Guard grouping: consecutive guarded combs that share one 64-bit dirty
  // word form a run dispatched by emitCombRunDispatch: a wordClean(word)
  // probe skips a clean word with one load+branch.
  // With a full topo order eval() interleaves prims itself and never calls
  // eval_comb_pass, so only emit it in the no-topo fallback case.
  if (!hasFullTopo) {
  os << "  inline void eval_comb_pass() {\n";
  llvm::SmallVector<Operation *> ordered;
  const bool blockOrder = !topoOrder(/*includePrims=*/false, ordered);
  if (blockOrder) {
    for (Operation &op : top) {
      if (isa<func::ReturnOp>(op) || isa<pyc::WireOp>(op))
        continue;
      ordered.push_back(&op);
    }
    // Constants and delay taps keep their value for the whole call, so they
    // are assigned once ahead of the passes.
    for (Operation *op : ordered)
      if (isa<arith::ConstantOp, pyc::ConstantOp, pyc::DelayTapOp>(*op))
        if (failed(emitCombAssign(*op, os, nt, /*ps=*/nullptr, &delayLoopLines)))
          return failure();
    // Block order may wake a comb that already ran, so one pass can leave the
    // design stale; repeat until every wake has been consumed.
    os << "    for (unsigned _pyc_iter = 0; ; ++_pyc_iter) {\n";
  }

  // A wordClean group pays off only when it can skip checks for several
  // combs. In the per-comb dispatch most guarded combs are interleaved with
  // plain wire ops, so only runs of >= 2 consecutive same-word guarded combs
  // with increasing indices are dispatched as a run; a singleton would add a
  // load+branch on the hot path.
  llvm::SmallVector<int64_t> combGuardWordOf;
  combGuardWordOf.reserve(ordered.size());
  for (Operation *op : ordered) {
    int64_t word = -1;
    if (auto comb = dyn_cast<pyc::CombOp>(*op))
      if (!hasDirtyPolledBoundaryInput(comb))
        word = combIndex.lookup(comb.getOperation()) / 64;
    combGuardWordOf.push_back(word);
  }
  llvm::SmallVector<bool> runContinues(ordered.size(), false);
  for (unsigned i = 0; i + 1 < ordered.size(); ++i)
    if (combGuardWordOf[i] >= 0 && combGuardWordOf[i] == combGuardWordOf[i + 1] &&
        combIndex.lookup(ordered[i]) < combIndex.lookup(ordered[i + 1]))
      runContinues[i] = true;

  // The first member of a run emits the whole run; the rest only advance.
  unsigned dispatchedUntil = 0;

  unsigned opIdx = 0;
  for (Operation *op : ordered) {
    if (auto a = dyn_cast<pyc::AssignOp>(*op)) {
      if (getValueCppStorage(a.getDst()) != CppStorageKind::Alias)
        os << "    " << nt.get(a.getDst()) << " = " << nt.get(a.getSrc()) << ";\n";
      ++opIdx;
      continue;
    }
    if (auto comb = dyn_cast<pyc::CombOp>(*op)) {
      unsigned index = combIndex.lookup(comb.getOperation());
      if (!hasDirtyPolledBoundaryInput(comb)) {
        if (opIdx >= dispatchedUntil) {
          if (runContinues[opIdx]) {
            unsigned end = opIdx + 2;
            while (runContinues[end - 1])
              ++end;
            llvm::SmallVector<unsigned> run;
            for (unsigned k = opIdx; k < end; ++k)
              run.push_back(combIndex.lookup(ordered[k]));
            emitCombRunDispatch(run, "    ", os);
            dispatchedUntil = end;
          } else {
            os << "    if (_pyc_comb_dirty.test(" << index << "u)) {\n";
            os << "      _pyc_comb_dirty.take(" << index << "u);\n";
            os << "      eval_comb_" << index << "();\n";
            os << "    }\n";
          }
        }
      } else {
        emitGuardedCombCall(comb, index, "    ", os, nt);
      }
      ++opIdx;
      continue;
    }
    if (auto a = dyn_cast<pyc::AssertOp>(*op)) {
      std::string msg = "pyc.assert failed";
      if (auto m = a.getMsgAttr())
        msg = m.getValue().str();
      os << "    if (!" << nt.get(a.getCond()) << ".toBool()) { std::cerr << " << cppStringLiteral(msg)
         << " << \"\\n\"; std::abort(); }\n";
      ++opIdx;
      continue;
    }
    if (isa<arith::ConstantOp,
            pyc::ConstantOp,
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
            pyc::AliasOp,
            pyc::ResetActiveOp,
            pyc::EqOp,
            pyc::UltOp,
            pyc::SltOp,
            pyc::TruncOp,
            pyc::ZextOp,
            pyc::SextOp,
            pyc::ExtractOp,
            pyc::DelayTapOp,
            pyc::ShliOp,
            pyc::LshriOp,
            pyc::AshriOp,
            pyc::ShlOp,
            pyc::LshrOp,
            pyc::AshrOp,
            arith::SelectOp>(*op)) {
      // Plain wire computation must run every pass: it feeds outputs, polled
      // combs, and downstream combs regardless of dirty state, so it must
      // never sit inside a wordClean guard group.
      if (blockOrder && isa<arith::ConstantOp, pyc::ConstantOp, pyc::DelayTapOp>(*op)) {
        ++opIdx;
        continue;
      }
      if (failed(emitCombAssign(*op, os, nt, /*ps=*/nullptr, &delayLoopLines)))
        return failure();
      ++opIdx;
      continue;
    }
    if (isa<pyc::FifoOp,
            pyc::AsyncFifoOp,
            pyc::AsyncMemNMOp,
            pyc::SyncMemNMOp,
            pyc::CdcSyncOp,
            pyc::InstanceOp,
            pyc::RegOp,
            pyc::DelayLineOp>(*op)) {
      // Primitives are evaluated in eval(), and regs only tick.
      ++opIdx;
      continue;
    }
    if (isa<func::ReturnOp, pyc::WireOp>(*op)) {
      ++opIdx;
      continue;
    }
    ++opIdx;
    return op->emitError("unsupported op for C++ emission: ") << op->getName();
  }
  if (blockOrder) {
    os << "    if (_pyc_comb_dirty.empty()) break;\n";
    os << "    if (_pyc_iter >= " << (combs.size() + 2) << "u) {\n";
    os << "      std::cerr << \"pyc eval_comb_pass failed to converge\" << \"\\n\";\n";
    os << "      std::abort();\n";
    os << "    }\n";
    os << "    }\n";
  }
  os << "  }\n\n";
  } // !hasFullTopo
  return success();
}

LogicalResult CppFuncEmitter::planParallelStages() {
  // Coarse-grained instance parallelism (--cpp-parallel-instances=N).
  //
  // Nothing here changes semantics: the stages are derived from the very same
  // dependency edges topoOrder used, so ordering ops by stage is still a valid
  // topological order and two ops sharing a stage are mutually independent.
  // Instances of one stage may therefore be evaluated on separate threads; the
  // only cross-thread state they touch (the fused-comb dirty words reached by
  // their result fanout) is deferred into a per-instance word buffer and merged
  // by the forking thread after the join, so no atomic and no lost wakeup.
  //
  // With --cpp-parallel-instances=1 (the default) every emission below is the
  // untouched serial path, which keeps the default byte-identical to the base
  // emitter.
  const unsigned requestedInstances =
      resolveCppParallelInstances(opts.parallelInstances);
  parallelInstances = requestedInstances >= 2 && hasFullTopo &&
                      instInfos.size() >= 2 &&
                      instInfos.size() <= kMaxParallelInstances;
  parallelThreads = parallelInstances ? requestedInstances : 0u;
  wakeWords =
              std::max(1u, static_cast<unsigned>((combs.size() + 63) / 64));
  // stage(op) is a valid topological position: ops that share a stage are
  // mutually independent, so the instances of one stage can be forked.
  //
  // Levelization alone is not enough to group instances: two independent
  // instances can sit at different levels only because their *input* comb
  // cones have different depths (in the motivating design one subsystem's
  // ports go through one extra top-level select stage). Sibling instances
  // therefore group by the layer
  // of instance-to-instance same-tick dependencies (all zero for two PE
  // clusters), take the deepest member's level as their fork point, and the
  // remaining ops are re-staged on top of that with the usual
  // "one past the deepest dependency" rule, which keeps the order valid.
  if (parallelInstances) {
    // producer mirrors topoOrder's valueProducer: results first, then the
    // single driver of each wire (a late pyc.assign overrides, as there).
    llvm::DenseMap<Value, unsigned> producer;
    for (unsigned i = 0; i < fullOrdered.size(); ++i) {
      Operation *op = fullOrdered[i];
      for (Value r : op->getResults())
        producer.try_emplace(r, i);
    }
    for (unsigned i = 0; i < fullOrdered.size(); ++i)
      if (auto a = dyn_cast<pyc::AssignOp>(*fullOrdered[i]))
        producer[a.getDst()] = i;

    auto depValues = [](Operation *op, llvm::SmallVectorImpl<Value> &out) {
      if (auto a = dyn_cast<pyc::AssignOp>(*op)) {
        out.push_back(a.getSrc());
        return;
      }
      for (Value v : op->getOperands())
        out.push_back(v);
    };

    llvm::SmallVector<unsigned> level(fullOrdered.size(), 0);
    llvm::SmallVector<Value, 16> deps;
    for (unsigned i = 0; i < fullOrdered.size(); ++i) {
      deps.clear();
      depValues(fullOrdered[i], deps);
      for (Value v : deps) {
        auto it = producer.find(v);
        if (it == producer.end() || it->second >= i)
          continue;
        level[i] = std::max(level[i], level[it->second] + 1);
      }
    }

    // Instance layer: 1 + deepest instance reachable through same-tick comb
    // logic. The walk stops at instance results, so a pure comb path between
    // two instances counts as a dependency while shared input cone does not.
    llvm::DenseMap<Operation *, unsigned> instLayer;
    llvm::DenseMap<unsigned, unsigned> groupLevel;
    for (unsigned i = 0; i < fullOrdered.size(); ++i) {
      Operation *op = fullOrdered[i];
      if (!isa<pyc::InstanceOp>(*op))
        continue;
      llvm::SmallDenseSet<Operation *, 16> visited;
      llvm::SmallVector<Operation *, 8> instDeps;
      llvm::SmallVector<Value, 32> work;
      depValues(op, work);
      while (!work.empty()) {
        Value v = work.pop_back_val();
        auto it = producer.find(v);
        if (it == producer.end())
          continue;
        Operation *p = fullOrdered[it->second];
        if (p == op)
          continue;
        if (isa<pyc::InstanceOp>(*p)) {
          instDeps.push_back(p);
          continue;
        }
        if (!visited.insert(p).second)
          continue;
        depValues(p, work);
      }
      unsigned layer = 0;
      for (Operation *dep : instDeps) {
        auto it = instLayer.find(dep);
        layer = std::max(layer, it == instLayer.end() ? 0u : it->second + 1);
      }
      instLayer[op] = layer;
      unsigned &deepest = groupLevel[layer];
      deepest = std::max(deepest, level[i]);
    }

    llvm::SmallVector<unsigned> stage(fullOrdered.size(), 0);
    for (unsigned i = 0; i < fullOrdered.size(); ++i) {
      Operation *op = fullOrdered[i];
      unsigned base = level[i];
      if (auto inst = dyn_cast<pyc::InstanceOp>(*op))
        base = std::max(base, groupLevel.lookup(instLayer.lookup(op)));
      deps.clear();
      depValues(op, deps);
      for (Value v : deps) {
        auto it = producer.find(v);
        if (it == producer.end() || it->second >= i)
          continue;
        base = std::max(base, stage[it->second] + 1);
      }
      stage[i] = base;
      opStage[op] = base;
      parallelStageCount = std::max(parallelStageCount, base + 1);
    }
  }
  return success();
}

} // namespace cpp_emit
} // namespace pyc
