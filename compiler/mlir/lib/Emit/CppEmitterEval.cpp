#include "CppEmitterImpl.h"

using namespace mlir;

namespace pyc {
namespace cpp_emit {

LogicalResult CppFuncEmitter::emitEval() {
  // Runs of guarded combs (see eval_comb_pass above) are computed on the exact
  // emitted sequence so a run never degenerates to a single member: the first
  // comb of a run maps to the comb indices of the whole run, every later
  // member to an empty list because its run already dispatched it.
  auto buildCombRuns = [&](llvm::ArrayRef<Operation *> ops, unsigned begin,
                           unsigned end) -> llvm::DenseMap<Operation *, llvm::SmallVector<unsigned>> {
    auto isRunComb = [&](Operation *op) {
      auto comb = dyn_cast<pyc::CombOp>(*op);
      return comb && !hasDirtyPolledBoundaryInput(comb);
    };
    llvm::DenseMap<Operation *, llvm::SmallVector<unsigned>> runs;
    for (unsigned i = begin; i < end;) {
      if (!isRunComb(ops[i])) {
        ++i;
        continue;
      }
      unsigned j = i + 1;
      while (j < end && isRunComb(ops[j]) &&
             combIndex.lookup(ops[j]) / 64 == combIndex.lookup(ops[i]) / 64 &&
             combIndex.lookup(ops[j]) > combIndex.lookup(ops[j - 1]))
        ++j;
      if (j - i >= 2) {
        llvm::SmallVector<unsigned> indices;
        for (unsigned k = i; k < j; ++k)
          indices.push_back(combIndex.lookup(ops[k]));
        runs[ops[i]] = std::move(indices);
        for (unsigned k = i + 1; k < j; ++k)
          runs[ops[k]] = {};
      }
      i = j;
    }
    return runs;
  };

  auto emitEvalNode =
      [&](Operation *op, llvm::StringRef indent, llvm::StringRef changedAnyVar = llvm::StringRef(),
          const llvm::DenseMap<Operation *, llvm::SmallVector<unsigned>> *runs = nullptr)
      -> LogicalResult {
    if (auto fifo = dyn_cast<pyc::FifoOp>(*op)) {
      emitFifoEvalWithCache(fifo, indent, changedAnyVar);
      return success();
    }
    if (auto fifo = dyn_cast<pyc::AsyncFifoOp>(*op)) {
      emitAsyncFifoEvalWithCache(fifo, indent, changedAnyVar);
      return success();
    }
    if (auto mem = dyn_cast<pyc::AsyncMemNMOp>(*op)) {
      emitAsyncMemEvalWithCache(mem, indent, changedAnyVar);
      return success();
    }
    if (auto inst = dyn_cast<pyc::InstanceOp>(*op)) {
      auto it = instIndex.find(inst.getOperation());
      if (it == instIndex.end())
        return inst.emitError("internal error: missing instance metadata");
      auto &ii = instInfos[it->second];
      emitInstanceEvalWithCache(ii, indent, changedAnyVar);
      return success();
    }
    if (auto a = dyn_cast<pyc::AssertOp>(*op)) {
      std::string msg = "pyc.assert failed";
      if (auto m = a.getMsgAttr())
        msg = m.getValue().str();
      os << indent << "if (!" << nt.get(a.getCond()) << ".toBool()) { std::cerr << " << cppStringLiteral(msg)
         << " << \"\\n\"; std::abort(); }\n";
      return success();
    }
    if (auto a = dyn_cast<pyc::AssignOp>(*op)) {
      if (getValueCppStorage(a.getDst()) != CppStorageKind::Alias)
        os << indent << nt.get(a.getDst()) << " = " << nt.get(a.getSrc()) << ";\n";
      return success();
    }
    if (auto comb = dyn_cast<pyc::CombOp>(*op)) {
      unsigned index = combIndex.lookup(comb.getOperation());
      if (!hasDirtyPolledBoundaryInput(comb)) {
        if (runs) {
          auto runIt = runs->find(op);
          if (runIt != runs->end()) {
            if (!runIt->second.empty())
              emitCombRunDispatch(runIt->second, indent, os);
            return success();
          }
        }
        os << indent << "if (_pyc_comb_dirty.test(" << index << "u)) {\n";
        os << indent << "  _pyc_comb_dirty.take(" << index << "u);\n";
        os << indent << "  eval_comb_" << index << "();\n";
        os << indent << "}\n";
      } else {
        emitGuardedCombCall(comb, index, indent, os, nt);
      }
      return success();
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
      if (failed(emitCombAssign(*op, os, nt, /*ps=*/nullptr, &delayLoopLines)))
        return failure();
      return success();
    }
    return op->emitError("unsupported op for C++ emission: ") << op->getName();
  };

  auto evalNodeIsNoop = [](Operation *op) {
    if (auto a = dyn_cast<pyc::AssignOp>(*op))
      return getValueCppStorage(a.getDst()) == CppStorageKind::Alias;
    if (auto a = dyn_cast<pyc::AliasOp>(*op))
      return getValueCppStorage(a.getResult()) == CppStorageKind::Alias;
    return false;
  };

  struct SccCompPlan {
    llvm::SmallVector<unsigned> nodes;
    llvm::SmallVector<unsigned> succ;
    unsigned indeg = 0;
    std::string key;
    bool cyclic = false;
  };

  auto buildEvalGraph = [&](llvm::SmallVector<Operation *> &nodes,
                            llvm::SmallVector<std::string> &nodeKeys,
                            llvm::SmallVector<llvm::SmallVector<unsigned>> &succ,
                            llvm::SmallVector<unsigned> &indeg) -> bool {
    nodes.clear();
    nodeKeys.clear();
    succ.clear();
    indeg.clear();

    llvm::DenseMap<Operation *, unsigned> nodeIndex;
    for (Operation &op : top) {
      if (isa<func::ReturnOp>(op) || isa<pyc::WireOp>(op) || isa<pyc::RegOp>(op) ||
          isa<pyc::DelayLineOp>(op) || isa<pyc::SyncMemNMOp>(op) || isa<pyc::CdcSyncOp>(op))
        continue;

      unsigned idx = static_cast<unsigned>(nodes.size());
      nodes.push_back(&op);
      nodeIndex.try_emplace(&op, idx);
      if (auto a = dyn_cast<pyc::AssignOp>(op))
        nodeKeys.push_back(nt.get(a.getDst()));
      else if (op.getNumResults() > 0)
        nodeKeys.push_back(nt.get(op.getResult(0)));
      else
        nodeKeys.push_back(sanitizeId(op.getName().getStringRef()) + "_" + std::to_string(idx));
    }

    if (nodes.empty())
      return false;

    llvm::DenseMap<Value, unsigned> valueProducer;
    llvm::DenseMap<Value, unsigned> wireAssign;
    llvm::DenseMap<Value, unsigned> wireAssignCount;
    for (auto it : llvm::enumerate(nodes)) {
      unsigned idx = static_cast<unsigned>(it.index());
      Operation *op = it.value();
      for (Value r : op->getResults())
        valueProducer.try_emplace(r, idx);
      if (auto a = dyn_cast<pyc::AssignOp>(*op)) {
        Value dst = a.getDst();
        unsigned &cnt = wireAssignCount[dst];
        cnt++;
        if (cnt == 1)
          wireAssign[dst] = idx;
      }
    }
    for (auto &it : wireAssignCount) {
      if (it.second > 1)
        return false;
    }
    for (auto &it : wireAssign)
      valueProducer[it.first] = it.second;

    succ.assign(nodes.size(), {});
    indeg.assign(nodes.size(), 0u);
    for (auto it : llvm::enumerate(nodes)) {
      unsigned idx = static_cast<unsigned>(it.index());
      Operation *op = it.value();
      llvm::SmallSet<unsigned, 8> deps;
      auto addDep = [&](Value v) {
        auto pIt = valueProducer.find(v);
        if (pIt == valueProducer.end())
          return;
        unsigned p = pIt->second;
        if (p == idx)
          return;
        deps.insert(p);
      };
      if (auto a = dyn_cast<pyc::AssignOp>(*op))
        addDep(a.getSrc());
      else
        for (Value v : op->getOperands())
          addDep(v);
      indeg[idx] = static_cast<unsigned>(deps.size());
      for (unsigned p : deps)
        succ[p].push_back(idx);
    }
    return true;
  };

  llvm::SmallVector<Operation *> sccNodes;
  llvm::SmallVector<std::string> sccNodeKeys;
  llvm::SmallVector<llvm::SmallVector<unsigned>> sccSucc;
  llvm::SmallVector<unsigned> sccIndeg;
  llvm::SmallVector<SccCompPlan> sccPlans;
  llvm::SmallVector<unsigned> sccCompOrder;
  bool hasSccWorklistPlan = false;

  if (buildEvalGraph(sccNodes, sccNodeKeys, sccSucc, sccIndeg)) {
    std::vector<int> index(sccNodes.size(), -1);
    std::vector<int> low(sccNodes.size(), 0);
    std::vector<unsigned> stack;
    std::vector<bool> inStack(sccNodes.size(), false);
    llvm::SmallVector<unsigned> nodeToComp(sccNodes.size(), 0);
    int nextIndex = 0;

    std::function<void(unsigned)> strongconnect = [&](unsigned v) {
      index[v] = nextIndex;
      low[v] = nextIndex;
      ++nextIndex;
      stack.push_back(v);
      inStack[v] = true;

      for (unsigned w : sccSucc[v]) {
        if (index[w] < 0) {
          strongconnect(w);
          low[v] = std::min(low[v], low[w]);
        } else if (inStack[w]) {
          low[v] = std::min(low[v], index[w]);
        }
      }

      if (low[v] == index[v]) {
        SccCompPlan comp;
        while (!stack.empty()) {
          unsigned w = stack.back();
          stack.pop_back();
          inStack[w] = false;
          nodeToComp[w] = static_cast<unsigned>(sccPlans.size());
          comp.nodes.push_back(w);
          if (w == v)
            break;
        }
        std::sort(comp.nodes.begin(), comp.nodes.end(), [&](unsigned a, unsigned b) { return sccNodeKeys[a] < sccNodeKeys[b]; });
        comp.key = sccNodeKeys[comp.nodes.front()];
        sccPlans.push_back(std::move(comp));
      }
    };

    for (unsigned v = 0; v < sccNodes.size(); ++v)
      if (index[v] < 0)
        strongconnect(v);

    llvm::SmallVector<llvm::SmallSet<unsigned, 8>> compSuccSet(sccPlans.size());
    for (unsigned v = 0; v < sccNodes.size(); ++v) {
      unsigned cv = nodeToComp[v];
      for (unsigned w : sccSucc[v]) {
        unsigned cw = nodeToComp[w];
        if (cv == cw) {
          if (v == w || sccPlans[cv].nodes.size() > 1)
            sccPlans[cv].cyclic = true;
          continue;
        }
        compSuccSet[cv].insert(cw);
      }
      if (sccPlans[cv].nodes.size() > 1)
        sccPlans[cv].cyclic = true;
    }

    for (unsigned c = 0; c < sccPlans.size(); ++c) {
      for (unsigned s : compSuccSet[c]) {
        sccPlans[c].succ.push_back(s);
        sccPlans[s].indeg++;
      }
      std::sort(sccPlans[c].succ.begin(), sccPlans[c].succ.end(),
                [&](unsigned a, unsigned b) { return sccPlans[a].key < sccPlans[b].key; });
    }

    auto cmpComp = [&](unsigned a, unsigned b) { return sccPlans[a].key > sccPlans[b].key; };
    std::vector<unsigned> heap;
    for (unsigned i = 0; i < sccPlans.size(); ++i)
      if (sccPlans[i].indeg == 0)
        heap.push_back(i);
    std::make_heap(heap.begin(), heap.end(), cmpComp);
    while (!heap.empty()) {
      std::pop_heap(heap.begin(), heap.end(), cmpComp);
      unsigned c = heap.back();
      heap.pop_back();
      sccCompOrder.push_back(c);
      for (unsigned s : sccPlans[c].succ) {
        if (--sccPlans[s].indeg == 0) {
          heap.push_back(s);
          std::push_heap(heap.begin(), heap.end(), cmpComp);
        }
      }
    }

    if (sccCompOrder.size() == sccPlans.size()) {
      for (const auto &comp : sccPlans) {
        if (comp.cyclic) {
          hasSccWorklistPlan = true;
          break;
        }
      }
    } else {
      hasSccWorklistPlan = false;
    }
  }

  // eval(): attempt a single-pass topological netlist schedule; if the graph has
  // cycles, fall back to a bounded fixed-point iteration.
  if (!hasFullTopo) {
    unsigned numPrims = static_cast<unsigned>(instInfos.size() + fifos.size() + asyncFifos.size() + asyncMemNMs.size());

    std::vector<std::string> primGroupMethods;
    if (numPrims > 0) {
      constexpr unsigned kPrimGroupSize = 64;
      unsigned groupIdx = 0;
      unsigned inGroup = 0;
      auto openGroup = [&]() {
        std::string methodName = "eval_prim_group_" + std::to_string(groupIdx++);
        primGroupMethods.push_back(methodName);
        os << "  inline void " << methodName << "(bool &_pyc_prim_changed) {\n";
        inGroup = 0;
      };
      auto closeGroup = [&]() { os << "  }\n\n"; };
      auto ensureGroup = [&]() {
        if (primGroupMethods.empty() || inGroup >= kPrimGroupSize) {
          if (!primGroupMethods.empty())
            closeGroup();
          openGroup();
        }
      };
      auto bumpGroup = [&]() { ++inGroup; };

      for (const auto &ii : instInfos) {
        ensureGroup();
        emitInstanceEvalWithCache(ii, "    ", "_pyc_prim_changed");
        bumpGroup();
      }
      for (auto fifo : fifos) {
        ensureGroup();
        emitFifoEvalWithCache(fifo, "    ", "_pyc_prim_changed");
        bumpGroup();
      }
      for (auto fifo : asyncFifos) {
        ensureGroup();
        emitAsyncFifoEvalWithCache(fifo, "    ", "_pyc_prim_changed");
        bumpGroup();
      }
      for (auto mem : asyncMemNMs) {
        ensureGroup();
        emitAsyncMemEvalWithCache(mem, "    ", "_pyc_prim_changed");
        bumpGroup();
      }
      if (!primGroupMethods.empty())
        closeGroup();
    }

    os << "  inline void eval_fixpoint_fallback_path() {\n";
    if (numPrims > 0) {
      os << "    for (unsigned _i = 0; _i < " << numPrims << "u; ++_i) {\n";
      os << "      bool _pyc_prim_changed = false;\n";
      for (const std::string &methodName : primGroupMethods)
        os << "      " << methodName << "(_pyc_prim_changed);\n";
      os << "      if (!_pyc_prim_changed) break;\n";
      os << "      eval_comb_pass();\n";
      os << "    }\n";
    }
    os << "  }\n\n";

    if (hasSccWorklistPlan && numPrims > 0) {
      std::vector<std::string> sccCompMethods;
      sccCompMethods.reserve(sccCompOrder.size());
      constexpr unsigned kSccNodeChunk = 256;
      unsigned compOrdinal = 0;
      for (unsigned c : sccCompOrder) {
        const auto &comp = sccPlans[c];
        llvm::SmallVector<unsigned> liveNodes;
        liveNodes.reserve(comp.nodes.size());
        for (unsigned node : comp.nodes)
          if (!evalNodeIsNoop(sccNodes[node]))
            liveNodes.push_back(node);
        if (liveNodes.empty())
          continue;
        std::string methodName = "eval_scc_comp_" + std::to_string(compOrdinal++);
        sccCompMethods.push_back(methodName);
        if (!comp.cyclic) {
          os << "  inline void " << methodName << "() {\n";
          for (unsigned node : liveNodes)
            if (failed(emitEvalNode(sccNodes[node], "    ")))
              return failure();
          os << "  }\n\n";
          continue;
        }
        const bool inlineBody = liveNodes.size() <= kSccNodeChunk;
        std::vector<std::string> partMethods;
        if (!inlineBody) {
          for (size_t begin = 0, partIdx = 0; begin < liveNodes.size();
               begin += kSccNodeChunk, ++partIdx) {
            size_t end = std::min(liveNodes.size(), begin + static_cast<size_t>(kSccNodeChunk));
            std::string partName = methodName + "_part_" + std::to_string(partIdx);
            partMethods.push_back(partName);
            os << "  inline void " << partName << "(bool &_pyc_prim_changed) {\n";
            for (size_t i = begin; i < end; ++i)
              if (failed(emitEvalNode(sccNodes[liveNodes[i]], "    ", "_pyc_prim_changed")))
                return failure();
            os << "  }\n\n";
          }
        }
        os << "  inline void " << methodName << "() {\n";
        unsigned iterCap = std::max(2u, numPrims + static_cast<unsigned>(comp.nodes.size()) + 2u);
        os << "    bool _pyc_converged = false;\n";
        os << "    for (unsigned _pyc_iter = 0; _pyc_iter < " << iterCap << "u; ++_pyc_iter) {\n";
        os << "      bool _pyc_prim_changed = false;\n";
        if (inlineBody) {
          for (unsigned node : liveNodes)
            if (failed(emitEvalNode(sccNodes[node], "      ", "_pyc_prim_changed")))
              return failure();
        } else {
          for (const std::string &partName : partMethods)
            os << "      " << partName << "(_pyc_prim_changed);\n";
        }
        os << "      if (!_pyc_prim_changed) { _pyc_converged = true; break; }\n";
        os << "    }\n";
        os << "    if (!_pyc_converged) {\n";
        os << "      std::cerr << \"pyc SCC fallback failed to converge\" << \"\\n\";\n";
        os << "      std::abort();\n";
        os << "    }\n";
        os << "  }\n\n";
      }

      os << "  inline void eval_fast_scc_path() {\n";
      for (const std::string &methodName : sccCompMethods)
        os << "    " << methodName << "();\n";
      os << "  }\n\n";
    }
  }

  std::vector<std::string> topoEvalMethods;
  std::vector<std::vector<std::string>> stageEvalMethods;
  std::vector<std::vector<unsigned>> stageInstIndices;
  if (parallelInstances) {
    stageEvalMethods.resize(parallelStageCount);
    stageInstIndices.resize(parallelStageCount);
    std::vector<std::vector<Operation *>> stageOps(parallelStageCount);
    for (Operation *op : fullOrdered) {
      unsigned stage = opStage.lookup(op);
      if (auto inst = dyn_cast<pyc::InstanceOp>(*op)) {
        auto it = instIndex.find(inst.getOperation());
        if (it != instIndex.end()) {
          stageInstIndices[stage].push_back(it->second);
          continue;
        }
      }
      stageOps[stage].push_back(op);
    }
    unsigned stageChunkNodes =
        opts.evalTopoChunkNodes ? opts.evalTopoChunkNodes : ~0u;
    for (unsigned stage = 0; stage < parallelStageCount; ++stage) {
      auto &ops = stageOps[stage];
      for (unsigned begin = 0, part = 0; begin < ops.size();
           begin += stageChunkNodes, ++part) {
        unsigned end = std::min<unsigned>(static_cast<unsigned>(ops.size()),
                                         begin + stageChunkNodes);
        std::string methodName = "eval_stage_" + std::to_string(stage) +
                                 "_part_" + std::to_string(part);
        stageEvalMethods[stage].push_back(methodName);
        os << "  inline void " << methodName << "() {\n";
        auto stageRuns = buildCombRuns(ops, begin, end);
        for (unsigned i = begin; i < end; ++i)
          if (failed(emitEvalNode(ops[i], "    ", llvm::StringRef(), &stageRuns)))
            return failure();
        os << "  }\n\n";
      }
    }
  } else if (hasFullTopo && !fullOrdered.empty()) {
    unsigned evalTopoChunkNodes =
        opts.evalTopoChunkNodes ? opts.evalTopoChunkNodes : ~0u;
    if (fullOrdered.size() > evalTopoChunkNodes) {
      topoEvalMethods.reserve((fullOrdered.size() + evalTopoChunkNodes - 1) / evalTopoChunkNodes);
      for (unsigned begin = 0, chunkIdx = 0; begin < fullOrdered.size(); begin += evalTopoChunkNodes, ++chunkIdx) {
        unsigned end = std::min<unsigned>(static_cast<unsigned>(fullOrdered.size()), begin + evalTopoChunkNodes);
        std::string methodName = "eval_topo_part_" + std::to_string(chunkIdx);
        topoEvalMethods.push_back(methodName);
        os << "  inline void " << methodName << "() {\n";
        auto chunkRuns = buildCombRuns(fullOrdered, begin, end);
        for (unsigned i = begin; i < end; ++i)
          if (failed(emitEvalNode(fullOrdered[i], "    ", llvm::StringRef(), &chunkRuns)))
            return failure();
        os << "  }\n\n";
      }
    }
  }

  auto ret = dyn_cast_or_null<func::ReturnOp>(f.getBody().front().getTerminator());
  if (!ret)
    return f.emitError("missing return");
  auto emitOutputPublish = [&](llvm::StringRef indent) {
    for (auto [i, v] : llvm::enumerate(ret.getOperands())) {
      if (isPlainEmittedName(outNames[i])) {
        os << indent << outNames[i] << " = " << nt.get(v) << ";\n";
        continue;
      }
      os << indent << "if (" << outNames[i] << " != " << nt.get(v) << ") "
         << outNames[i] << " = " << nt.get(v) << ";\n";
    }
  };

  os << "  void eval() {\n";
  // A delay tap is state: its wire must carry the value of the last commit
  // even when nothing else is dirty and the gate returns early below. The
  // op also appears in the scheduled body, where the refresh is a no-op
  // copy of the same value.
  if (evalGateOn) {
    for (auto tap : delayTaps) {
      auto delay = tap.getLine().getDefiningOp<pyc::DelayLineOp>();
      auto depth = tap.getDepth();
      if (!delay || !depth)
        return tap.emitError("invalid delay tap source or depth");
      os << "    " << nt.get(tap.getTap()) << " = "
         << delayTapReadExpr(delay, static_cast<unsigned>(*depth), nt,
                             delayLoopLines)
         << ";\n";
    }
  }
  if (evalGateOn) {
    os << "    const std::uint64_t _pyc_eval_gate_miss = !_pyc_eval_gate_valid | !_pyc_comb_dirty.empty()";
    for (unsigned argIndex : evalGateArgs)
      os << "\n        | (_pyc_eval_gate_in_" << argIndex << " != "
         << nt.get(f.getArgument(argIndex)) << ")";
    os << ";\n";
    os << "    if (_pyc_eval_gate_miss == 0) {\n";
    emitOutputPublish("      ");
    os << "      return;\n    }\n";
  }
  if (parallelInstances) {
    for (unsigned stage = 0; stage < parallelStageCount; ++stage) {
      for (const std::string &methodName : stageEvalMethods[stage])
        os << "    " << methodName << "();\n";
      const std::vector<unsigned> &insts = stageInstIndices[stage];
      if (insts.empty())
        continue;
      // One fork per stage. Each instance publishes its result wires and its
      // comb dirty words into its own buffer; the forking thread merges the
      // buffers in instance order, so the shared dirty set never sees two
      // concurrent writers.
      os << "    {\n";
      os << "      std::uint64_t _pyc_wake[" << insts.size() << "]["
         << wakeWords << "] = {};\n";
      if (insts.size() == 1) {
        os << "      eval_instance_cached_" << insts[0] << "(_pyc_wake[0]);\n";
      } else {
        os << "      pyc::cpp::ForkJoinPool<" << parallelThreads
           << ">::instance().run(" << insts.size()
           << ", [&](unsigned _pyc_worker) {\n";
        os << "        switch (_pyc_worker) {\n";
        for (unsigned slot = 0; slot < insts.size(); ++slot)
          os << "          case " << slot << "u: eval_instance_cached_"
             << insts[slot] << "(_pyc_wake[" << slot << "]); return;\n";
        os << "        }\n";
        os << "      });\n";
      }
      if (!combs.empty()) {
        os << "      for (unsigned _pyc_i = 0; _pyc_i < " << insts.size()
           << "u; ++_pyc_i)\n";
        os << "        for (unsigned _pyc_w = 0; _pyc_w < " << wakeWords
           << "u; ++_pyc_w)\n";
        os << "          if (_pyc_wake[_pyc_i][_pyc_w])\n";
        os << "            _pyc_comb_dirty.markWordUnchecked(_pyc_w, _pyc_wake[_pyc_i][_pyc_w]);\n";
      }
      os << "    }\n";
    }
  } else if (hasFullTopo) {
    if (!topoEvalMethods.empty()) {
      for (const std::string &methodName : topoEvalMethods)
        os << "    " << methodName << "();\n";
    } else {
      auto evalRuns = buildCombRuns(fullOrdered, 0, fullOrdered.size());
      for (Operation *op : fullOrdered)
        if (failed(emitEvalNode(op, "    ", llvm::StringRef(), &evalRuns)))
          return failure();
    }
  } else {
    os << "    eval_comb_pass();\n";
    unsigned numPrims = static_cast<unsigned>(instInfos.size() + fifos.size() + asyncFifos.size() + asyncMemNMs.size());
    if (hasSccWorklistPlan && numPrims > 0) {
      os << "    if (_pyc_sim_fast_enable) {\n";
      os << "      #ifndef PYC_DISABLE_SCC_WORKLIST_EVAL\n";
      os << "      eval_fast_scc_path();\n";
      os << "      #else\n";
      os << "      eval_fixpoint_fallback_path();\n";
      os << "      #endif\n";
      os << "    } else {\n";
      os << "      eval_fixpoint_fallback_path();\n";
      os << "    }\n";
    } else {
      os << "    eval_fixpoint_fallback_path();\n";
    }
  }

  // Connect return values to output ports.
  emitOutputPublish("    ");
  if (evalGateOn) {
    for (unsigned argIndex : evalGateArgs)
      os << "    _pyc_eval_gate_in_" << argIndex << " = "
         << nt.get(f.getArgument(argIndex)) << ";\n";
    os << "    _pyc_eval_gate_valid = true;\n";
  }

  os << "  }\n\n";
  return success();
}

} // namespace cpp_emit
} // namespace pyc
