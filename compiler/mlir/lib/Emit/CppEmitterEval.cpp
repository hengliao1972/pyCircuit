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
  // A changed input port marks the combs that read it.
  llvm::DenseSet<unsigned> scannedPorts;
  for (const auto &scan : portScans) {
    scannedPorts.insert(scan.argIndex);
    os << "    if (" << nt.get(f.getArgument(scan.argIndex)) << " != _pyc_port_in_"
       << scan.argIndex << ") {\n";
    os << "      _pyc_port_in_" << scan.argIndex << " = "
       << nt.get(f.getArgument(scan.argIndex)) << ";\n";
    for (auto [word, mask] : scan.words)
      os << "      _pyc_comb_dirty.markWordUnchecked(" << word << "u, 0x"
         << llvm::utohexstr(mask) << "ull);\n";
    os << "    }\n";
  }
  if (evalGateOn) {
    os << "    const std::uint64_t _pyc_eval_gate_miss = !_pyc_eval_gate_valid | !_pyc_comb_dirty.empty()";
    for (unsigned argIndex : evalGateArgs)
      if (!scannedPorts.contains(argIndex))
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
    // Primitives are inline in eval_comb_pass() on this path.
    os << "    eval_comb_pass();\n";
  }

  // Connect return values to output ports.
  emitOutputPublish("    ");
  if (evalGateOn) {
    for (unsigned argIndex : evalGateArgs)
      if (!scannedPorts.contains(argIndex))
        os << "    _pyc_eval_gate_in_" << argIndex << " = "
           << nt.get(f.getArgument(argIndex)) << ";\n";
    os << "    _pyc_eval_gate_valid = true;\n";
  }

  os << "  }\n\n";
  return success();
}

} // namespace cpp_emit
} // namespace pyc
