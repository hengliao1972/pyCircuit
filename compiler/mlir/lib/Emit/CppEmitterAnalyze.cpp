#include "CppEmitterImpl.h"

using namespace mlir;

namespace pyc {
namespace cpp_emit {

std::tuple<std::string, std::string, std::string> CppFuncEmitter::delayBinding(pyc::DelayLineOp delay) {
  const std::string inst = nt.get(delay.getQ()) + "_inst";
  if (auto idAttr = delay->getAttrOfType<IntegerAttr>("pyc.loop_id")) {
    const int64_t raw = idAttr.getValue().getSExtValue();
    const unsigned dw = bitWidth(delay.getQ().getType());
    if (auto da = delay.getDepth()) {
      const int64_t key = raw * 256 + *da;
      auto it = delayLoopLines.find(key);
      if (it != delayLoopLines.end()) {
        long lane = 0;
        for (pyc::DelayLineOp c : it->second) {
          if (c == delay)
            break;
          ++lane;
        }
        const std::string loop = "delay_loop_" + std::to_string(key);
        return {"", loop + ".lane_pending(" + std::to_string(lane) + "u)",
                "reinterpret_cast<pyc::cpp::Wire<" + std::to_string(dw) +
                    "> *>(" + loop + ".lane_qnext_raw(" +
                    std::to_string(lane) + "u))"};
      }
    }
  }
  return {inst, inst + "->pending", inst + "->qNext"};
}

std::pair<std::string, std::string> CppFuncEmitter::probePendingNext(pyc::RegOp r) {
  if (auto idAttr = r->getAttrOfType<IntegerAttr>("pyc.loop_id")) {
    const int64_t id = idAttr.getValue().getSExtValue();
    // Lane index within the loop = position in regLoopRegs[id].
    long lane = 0;
    if (auto it = regLoopRegs.find(id); it != regLoopRegs.end()) {
      for (pyc::RegOp cand : it->second) {
        if (cand == r)
          break;
        ++lane;
      }
    }
    std::string loop = regLoopName(id);
    // lane_pending/lane_write_data return pointers; keep the '&' at the
    // call site out of this string (callers concatenate it verbatim
    // after &). lane_write_data is the lane's own q storage, so it holds
    // the written value once commit ran; the cast reinterprets that
    // standard-layout storage as the value (a scalar Wire<W>).
    const std::string valTy = "pyc::cpp::Wire<" +
                             std::to_string(bitWidth(r.getQ().getType())) + ">";
    return {loop + ".lane_pending(" + std::to_string(lane) + "u)",
            "reinterpret_cast<" + valTy + " *>(" + loop +
                ".lane_write_data(" + std::to_string(lane) + "u))"};
  }
  return {nt.get(r.getQ()) + "_inst->pending",
          nt.get(r.getQ()) + "_inst->qNext"};
}

std::uint64_t CppFuncEmitter::scheduleSlot(mlir::Operation *op) {
  if (!op || op->getNumResults() == 0)
    return std::numeric_limits<uint64_t>::max();
  auto it = schedule->valueToNode.find(op->getResult(0));
  if (it == schedule->valueToNode.end())
    return std::numeric_limits<uint64_t>::max();
  return schedule->nodes[it->second].slot;
}

template <typename T> void CppFuncEmitter::sortBySchedule(T &operations) {
  llvm::stable_sort(operations, [&](auto lhs, auto rhs) {
    return scheduleSlot(lhs.getOperation()) < scheduleSlot(rhs.getOperation());
  });
}

LogicalResult CppFuncEmitter::analyzeStateLoops() {
  // Sequential primitive instances.

  for (Operation &op : top) {
    if (auto r = dyn_cast<pyc::RegOp>(op))
      regs.push_back(r);
    else if (auto delay = dyn_cast<pyc::DelayLineOp>(op))
      delayLines.push_back(delay);
    else if (auto tap = dyn_cast<pyc::DelayTapOp>(op))
      delayTaps.push_back(tap);
    else if (auto fifo = dyn_cast<pyc::FifoOp>(op))
      fifos.push_back(fifo);
    else if (auto mem = dyn_cast<pyc::AsyncMemNMOp>(op))
      asyncMemNMs.push_back(mem);
    else if (auto mem = dyn_cast<pyc::SyncMemNMOp>(op))
      syncMemNMs.push_back(mem);
    else if (auto fifo = dyn_cast<pyc::AsyncFifoOp>(op))
      asyncFifos.push_back(fifo);
    else if (auto s = dyn_cast<pyc::CdcSyncOp>(op))
      cdcSyncs.push_back(s);
    else if (auto inst = dyn_cast<pyc::InstanceOp>(op))
      instances.push_back(inst);
    else if (auto comb = dyn_cast<pyc::CombOp>(op))
      combs.push_back(comb);
  }
  for (pyc::DelayTapOp tap : delayTaps)
    os << "  " << cppType(tap.getTap().getType()) << " " << nt.get(tap.getTap())
       << "_qNext{};\n";

  // Tick-fuse (compute/commit merge) classification. A reg is direct-write-safe
  // iff its d/rst/en do not depend, through the value graph, on any state
  // output of this module (reg/delay q and tap, mem/fifo/cdc outputs,
  // instance results): those only change at their own commit, so reading them
  // in another element's single-phase update is an ordering hazard. Comb
  // results, top ports and pure ops over them are stable snapshots for this
  // edge. Only enabled when every reg/delay shares one clock (fast edge).
  for (auto r : regs)
    stateOutputs.insert(r.getQ());
  for (auto delay : delayLines)
    stateOutputs.insert(delay.getQ());
  for (auto tap : delayTaps)
    stateOutputs.insert(tap.getTap());
  for (auto fifo : fifos) {
    stateOutputs.insert(fifo.getInReady());
    stateOutputs.insert(fifo.getOutValid());
    stateOutputs.insert(fifo.getOutData());
  }
  for (auto mem : asyncMemNMs)
    for (auto rd : mem.getRdatas())
      stateOutputs.insert(rd);
  for (auto mem : syncMemNMs)
    for (auto rd : mem.getRdatas())
      stateOutputs.insert(rd);
  for (auto fifo : asyncFifos) {
    stateOutputs.insert(fifo.getInReady());
    stateOutputs.insert(fifo.getOutValid());
    stateOutputs.insert(fifo.getOutData());
  }
  for (auto sync : cdcSyncs)
    stateOutputs.insert(sync.getOut());
  for (auto inst : instances)
    for (Value out : inst.getResults())
      stateOutputs.insert(out);
  auto dependsOnState = [&](Value root) -> bool {
    llvm::SmallSet<Operation *, 32> visited;
    llvm::SmallVector<Value> work{root};
    while (!work.empty()) {
      Value v = work.pop_back_val();
      if (stateOutputs.count(v))
        return true;
      Operation *def = v.getDefiningOp();
      if (!def || isa<pyc::CombOp>(def))
        continue; // top port, or comb boundary evaluated before the edge
      if (!visited.insert(def).second)
        continue;
      for (Value operand : def->getOperands())
        work.push_back(operand);
      // pyc.wire has no operands; follow its pyc.assign driver.
      if (isa<pyc::WireOp>(def)) {
        for (OpOperand &use : v.getUses()) {
          if (use.getOperandNumber() != 0)
            continue;
          if (auto assign = dyn_cast<pyc::AssignOp>(use.getOwner()))
            work.push_back(assign.getSrc());
        }
      }
    }
    return false;
  };
  bool tickFuseSingleClock = true;
  std::string tickFuseClk;
  auto noteTickFuseClk = [&](Value clk) {
    std::string name = nt.get(clk);
    if (tickFuseClk.empty())
      tickFuseClk = std::move(name);
    else if (tickFuseClk != name)
      tickFuseSingleClock = false;
  };
  for (auto r : regs)
    noteTickFuseClk(r.getClk());
  for (auto delay : delayLines)
    noteTickFuseClk(delay.getClk());
  llvm::DenseSet<Operation *> fusedRegOps;
  if (tickFuseSingleClock && !tickFuseClk.empty())
    for (auto r : regs)
      if (!dependsOnState(r.getNext()) && !dependsOnState(r.getRst()))
        fusedRegOps.insert(r.getOperation());

  // RegLoop grouping: scalar regs carrying pyc.loop_id lower into per-loop
  // width-erased pyc::cpp::RegLoop members; everything else keeps the
  // per-reg expansion. Map: loop id -> regs in IR order (widths may mix).
  llvm::DenseSet<int64_t> fusedRegLoops; // loops whose lanes are all fused
  llvm::SmallVector<pyc::RegOp> unloopedRegs;
  // Control refinement: lanes share one RegLoop only when their rst wires
  // match too (clk is already the loop id), so every emitted loop has one
  // uniform control pointer. Groups are numbered by first appearance; the
  // rewritten pyc.loop_id below keeps every consumer consistent.
  std::map<std::tuple<int64_t, const void *>, int64_t> regCtrlGroups;
  for (pyc::RegOp r : regs) {
    auto idAttr = r->getAttrOfType<IntegerAttr>("pyc.loop_id");
    if (!idAttr) {
      unloopedRegs.push_back(r);
      continue;
    }
    const int64_t id = idAttr.getValue().getSExtValue();
    // Fused (single-phase) and phased lanes live in separate loops; widths
    // mix inside one width-erased RegLoopDyn (per-lane word count).
    const bool fused = fusedRegOps.count(r.getOperation());
    const auto cgKey =
        std::make_tuple(id, r.getRst().getAsOpaquePointer());
    const auto [git, inserted] = regCtrlGroups.try_emplace(
        cgKey, static_cast<int64_t>(regCtrlGroups.size()));
    const int64_t key = git->second * 2 + fused;
    if (fused)
      fusedRegLoops.insert(key);
    regLoopRegs[key].push_back(r);
    r->setAttr("pyc.loop_id",
               IntegerAttr::get(IntegerType::get(r->getContext(), 64), key));
  }
  for (auto &kv : regLoopRegs)
    regLoopIds.push_back(kv.first);
  std::sort(regLoopIds.begin(), regLoopIds.end());
  // Loops that keep the two-phase compute/commit protocol.
  for (int64_t loopId : regLoopIds)
    (fusedRegLoops.count(loopId) ? fusedRegLoopIds : phasedRegLoopIds)
        .push_back(loopId);
  // Rewrite the reg list so the per-reg paths skip looped regs.
  regs.clear();
  for (pyc::RegOp r : unloopedRegs)
    regs.push_back(r);

  // DelayLoop buckets: key = (loop_id, depth); width is per-lane now.
  llvm::SmallVector<pyc::DelayLineOp> unloopedDelays;
  // Same control refinement as RegLoop: rst must match within one
  // DelayLoop. The rewritten pyc.loop_id carries the refined group id, so
  // every raw*256+depth recomputation downstream stays consistent.  The
  // dialect caps depth at 255, so these packed keys cannot alias.
  std::map<std::tuple<int64_t, const void *>, int64_t> delayCtrlGroups;
  for (pyc::DelayLineOp dl : delayLines) {
    auto idAttr = dl->getAttrOfType<IntegerAttr>("pyc.loop_id");
    auto depthAttr = dl.getDepth();
    if (!idAttr || !depthAttr) {
      unloopedDelays.push_back(dl);
      continue;
    }
    const int64_t raw = idAttr.getValue().getSExtValue();
    const auto cgKey =
        std::make_tuple(raw, dl.getRst().getAsOpaquePointer());
    const auto [git, inserted] = delayCtrlGroups.try_emplace(
        cgKey, static_cast<int64_t>(delayCtrlGroups.size()));
    dl->setAttr("pyc.loop_id",
                IntegerAttr::get(IntegerType::get(dl->getContext(), 64),
                                 git->second));
    const int64_t key =
        git->second * 256 + *depthAttr;
    delayLoopLines[key].push_back(dl);
  }
  for (auto &kv : delayLoopLines)
    delayLoopIds.push_back(kv.first);
  std::sort(delayLoopIds.begin(), delayLoopIds.end());
  delayLines.clear();
  for (pyc::DelayLineOp dl : unloopedDelays)
    delayLines.push_back(dl);

  // Reset hoisting: read each distinct reset signal once per rising edge and
  // let every loop group dispatch to reset/fast runtime verbs.
  llvm::DenseMap<Value, unsigned> loopResetIndex;
  auto noteResetSignal = [&](Value rst) -> unsigned {
    auto it = loopResetIndex.find(rst);
    if (it != loopResetIndex.end())
      return it->second;
    unsigned idx = static_cast<unsigned>(loopResetSignals.size());
    loopResetSignals.push_back(rst);
    loopResetIndex[rst] = idx;
    return idx;
  };
  for (int64_t loopId : phasedRegLoopIds)
    phasedReset[loopId] = noteResetSignal(regLoopRegs[loopId].front().getRst());
  for (int64_t dbk : delayLoopIds)
    delayReset[dbk] = noteResetSignal(delayLoopLines[dbk].front().getRst());
  for (int64_t loopId : fusedRegLoopIds)
    fusedReset[loopId] = noteResetSignal(regLoopRegs[loopId].front().getRst());
  for (int64_t loopId : fusedRegLoopIds) {
    unsigned idx = fusedReset[loopId];
    if (llvm::find(fusedResetSignals, idx) == fusedResetSignals.end())
      fusedResetSignals.push_back(idx);
  }
  llvm::SmallVector<unsigned, 4> delayResetSignals;
  for (int64_t dbk : delayLoopIds) {
    unsigned idx = delayReset[dbk];
    if (llvm::find(delayResetSignals, idx) == delayResetSignals.end())
      delayResetSignals.push_back(idx);
  }

  auto regKey = [&](pyc::RegOp r) { return nt.get(r.getQ()); };
  // DelayLoop-aware binding text: {inst, pending, qNext}. inst is empty when
  // looped; callers use the accessors (pointer-returning) verbatim.
  // Probe write-intent binding for a scalar reg: either its pycReg inst
  // (unlooped) or the owning RegLoop's lane storage. Returns the C++ text
  // for `&...pending` and the write-data storage. RegLoop lanes report q
  // itself (read after commit); unlooped regs keep the two-phase qNext.
  auto delayKey = [&](pyc::DelayLineOp delay) { return nt.get(delay.getQ()); };
  auto delayTapKey = [&](pyc::DelayTapOp tap) { return nt.get(tap.getTap()); };
  auto fifoKey = [&](pyc::FifoOp f) { return nt.get(f.getInReady()); };
  auto memKey = [&](pyc::AsyncMemNMOp m) -> std::string {
    if (auto nameAttr = m.getName())
      return sanitizeId(*nameAttr);
    return m.getRdatas().empty() ? "" : nt.get(*m.getRdatas().begin());
  };
  auto syncMemNMKey = [&](pyc::SyncMemNMOp m) -> std::string {
    if (auto nameAttr = m.getName())
      return sanitizeId(*nameAttr);
    return m.getRdatas().empty() ? "" : nt.get(*m.getRdatas().begin());
  };
  auto cdcKey = [&](pyc::CdcSyncOp s) { return nt.get(s.getOut()); };

  std::sort(regs.begin(), regs.end(), [&](pyc::RegOp a, pyc::RegOp b) { return regKey(a) < regKey(b); });
  std::sort(delayLines.begin(), delayLines.end(), [&](pyc::DelayLineOp a, pyc::DelayLineOp b) {
    return delayKey(a) < delayKey(b);
  });
  std::sort(delayTaps.begin(), delayTaps.end(), [&](pyc::DelayTapOp a, pyc::DelayTapOp b) {
    return delayTapKey(a) < delayTapKey(b);
  });
  std::sort(fifos.begin(), fifos.end(), [&](pyc::FifoOp a, pyc::FifoOp b) { return fifoKey(a) < fifoKey(b); });
  std::sort(asyncMemNMs.begin(), asyncMemNMs.end(), [&](pyc::AsyncMemNMOp a, pyc::AsyncMemNMOp b) { return memKey(a) < memKey(b); });
  std::sort(syncMemNMs.begin(), syncMemNMs.end(), [&](pyc::SyncMemNMOp a, pyc::SyncMemNMOp b) { return syncMemNMKey(a) < syncMemNMKey(b); });
  {
    unsigned nmSeq = 0;
    for (auto mem : syncMemNMs) {
      std::string instName = "m" + std::to_string(nmSeq++) + "_inst";
      if (auto nameAttr = mem.getName())
        instName = sanitizeId(*nameAttr);
      syncMemNMInstName.try_emplace(mem.getOperation(), instName);
    }
  }
  std::sort(cdcSyncs.begin(), cdcSyncs.end(), [&](pyc::CdcSyncOp a, pyc::CdcSyncOp b) { return cdcKey(a) < cdcKey(b); });
  sortBySchedule(fifos);
  sortBySchedule(asyncMemNMs);
  sortBySchedule(asyncFifos);
  sortBySchedule(combs);

  for (auto [i, comb] : llvm::enumerate(combs))
    combIndex.try_emplace(comb.getOperation(), static_cast<unsigned>(i));
  for (const EmissionScheduleNode &node : schedule->nodes) {
    if (isa<pyc::CombOp>(node.operation) &&
        !combIndex.contains(node.operation))
      return node.operation->emitError(
          "C++ emitter cannot map schedule node to a comb execution unit");
    if (!isa<pyc::CombOp, pyc::InstanceOp, pyc::RegOp, pyc::DelayLineOp,
             pyc::FifoOp, pyc::AsyncMemNMOp, pyc::SyncMemNMOp, pyc::AsyncFifoOp,
             pyc::CdcSyncOp>(node.operation))
      return node.operation->emitError(
          "C++ emitter cannot map schedule node to a supported execution or state-source unit");
  }
  // Decided here (not at eval emission) because the dirty set capacity and
  // the primitive dirty bits depend on which eval path the function takes.
  hasFullTopo = topoOrderOps(/*includePrims=*/true, fullOrdered);
  return success();
}

unsigned CppFuncEmitter::instancePackedCacheWordCount(const InstInfo &ii) {
  std::size_t words = 0;
  auto inst = ii.op;
  for (unsigned i = 0; i < inst.getNumOperands(); ++i) {
    if (i < ii.clockOnlyIn.size() && ii.clockOnlyIn[i])
      continue;
    words += packedWireWordCount(inst.getOperand(i).getType());
  }
  return static_cast<unsigned>(words);
}

bool CppFuncEmitter::usePackedInstanceEvalCache(const InstInfo &ii) {
  auto inst = ii.op;
  unsigned packedWords = instancePackedCacheWordCount(ii);
  return packedWords > 0 &&
         ((inst.getNumOperands() >= kPackedInstanceCacheOperandThreshold) ||
          (packedWords >= kPackedInstanceCacheWordThreshold));
}

bool CppFuncEmitter::isClockedExt(const InstInfo &ii) {
  pyc::InstanceOp inst = ii.op;
  return ii.ext && llvm::any_of(inst.getOperandTypes(), [](Type t) {
           return isa<pyc::ClockType>(t);
         });
}

LogicalResult CppFuncEmitter::analyzeEvalGateAndInstances() {
  // Model-level eval gate: skip eval() when no comb is dirty and no input
  // that can reach an evaluated node changed. Primitives that read state
  // outputs directly have no dirty mark, so such modules are excluded.
  auto readsStateDirectly = [&](Value root) {
    llvm::SmallVector<Value> work{root};
    llvm::DenseSet<Value> seen;
    while (!work.empty()) {
      Value value = work.pop_back_val();
      if (!seen.insert(value).second)
        continue;
      if (stateOutputs.contains(value))
        return true;
      Operation *producer = value.getDefiningOp();
      if (!producer || isa<pyc::CombOp>(producer))
        continue;
      if (isa<pyc::RegOp, pyc::DelayLineOp, pyc::FifoOp, pyc::AsyncMemNMOp,
              pyc::SyncMemNMOp, pyc::AsyncFifoOp, pyc::CdcSyncOp>(producer))
        return true;
      for (Value operand : producer->getOperands())
        work.push_back(operand);
    }
    return false;
  };
  auto readsStateDirectlyAny = [&](const auto &ops) {
    for (auto op : ops)
      for (Value operand : op->getOperands())
        if (readsStateDirectly(operand))
          return true;
    return false;
  };
  // Below this many combs the gate check costs more than the dispatch it skips.
  evalGateOn = instances.empty() && combs.size() >= 16 &&
              !readsStateDirectlyAny(fifos) &&
              !readsStateDirectlyAny(asyncMemNMs) &&
              !readsStateDirectlyAny(syncMemNMs) &&
              !readsStateDirectlyAny(asyncFifos) &&
              !readsStateDirectlyAny(cdcSyncs);

  // Change-driven inputs use producer activity; external boundaries are polled.
  // An input port is compared once per eval() and marks the combs that read
  // it; every other polled input keeps a per-comb snapshot.
  llvm::DenseMap<unsigned, llvm::SmallVector<std::uint64_t>> portWords;
  const unsigned numWords = static_cast<unsigned>((combs.size() + 63) / 64);
  if (!combs.empty()) {
    os << "  // Per-comb input snapshots for change-driven evaluation.\n";
    for (auto [index, comb] : llvm::enumerate(combs)) {
      for (auto [inputIndex, input] : llvm::enumerate(comb.getInputs())) {
        if (isDirtyDrivenInput(input))
          continue;
        if (auto port = getPortArgument(input)) {
          auto &words = portWords[port.getArgNumber()];
          if (words.empty())
            words.assign(numWords, 0);
          words[index / 64] |= std::uint64_t{1} << (index % 64);
          continue;
        }
        os << "  " << cppType(input.getType()) << " _pyc_comb_" << index
           << "_input_" << inputIndex << "{};\n";
      }
    }
  }
  if (!portWords.empty()) {
    os << "  // Input-port snapshots for the eval() entry scan.\n";
    llvm::SmallVector<unsigned> ports(llvm::map_range(portWords, [](auto &it) { return it.first; }));
    llvm::sort(ports);
    for (unsigned argIndex : ports) {
      os << "  " << cppType(f.getArgument(argIndex).getType()) << " _pyc_port_in_"
         << argIndex << "{};\n";
      llvm::SmallVector<std::pair<unsigned, std::uint64_t>> words;
      for (auto [w, mask] : llvm::enumerate(portWords[argIndex]))
        if (mask)
          words.emplace_back(static_cast<unsigned>(w), mask);
      portScans.push_back({argIndex, std::move(words)});
    }
    os << "\n";
  } else if (!combs.empty()) {
    os << "\n";
  }

  if (evalGateOn) {
    ModuleOp gateModule = f->getParentOfType<ModuleOp>();
    llvm::DenseMap<std::pair<Operation *, unsigned>, bool> gateMemo;
    os << "  // Eval gate: inputs that can change evaluated results.\n";
    for (unsigned argIndex = 0; argIndex < f.getNumArguments(); ++argIndex)
      if (!argumentIsClockOnly(f, argIndex, gateModule, gateMemo)) {
        evalGateArgs.push_back(argIndex);
        os << "  " << cppType(f.getArgument(argIndex).getType())
           << " _pyc_eval_gate_in_" << argIndex << "{};\n";
      }
    os << "  bool _pyc_eval_gate_valid = false;\n";
  }

  sortBySchedule(instances);

  instInfos.reserve(instances.size());
  ModuleOp mod = f->getParentOfType<ModuleOp>();
  if (!mod)
    return f.emitError("C++ emitter: missing parent module for instance resolution");

  llvm::DenseMap<std::pair<Operation *, unsigned>, bool> clockOnlyMemo;
  if (!instances.empty()) {
    for (auto inst : instances) {
      auto calleeAttr = inst->getAttrOfType<FlatSymbolRefAttr>("callee");
      if (!calleeAttr)
        return inst.emitError("missing required FlatSymbolRefAttr `callee`");
      // A callee is either a func.func or an opaque pyc.ext_module boundary.
      pyc::ExtModuleOp ext = mod.lookupSymbol<pyc::ExtModuleOp>(calleeAttr.getValue());
      func::FuncOp callee;
      if (!ext) {
        callee = mod.lookupSymbol<func::FuncOp>(calleeAttr.getValue());
        if (!callee)
          return inst.emitError("callee symbol not found: ") << calleeAttr.getValue();
      }

      std::vector<std::string> inPorts;
      std::vector<std::string> outPorts;
      if (ext)
        computeUniqueExtPortNames(ext, inPorts, outPorts);
      else
        computeUniquePortNames(callee, inPorts, outPorts);
      if (inPorts.size() != inst.getNumOperands())
        return inst.emitError("operand count does not match callee signature: inst=")
               << inst.getNumOperands() << ", callee=" << inPorts.size()
               << " (" << calleeAttr.getValue() << ")";
      if (outPorts.size() != inst.getNumResults())
        return inst.emitError("result count does not match callee signature: inst=")
               << inst.getNumResults() << ", callee=" << outPorts.size()
               << " (" << calleeAttr.getValue() << ")";

      std::string childType = sanitizeId(ext ? ext.getSymName() : callee.getSymName());
      std::string base = "inst";
      if (auto nameAttr = inst.getName())
        base = sanitizeId(*nameAttr);
      else
        base = childType + std::string("_inst");
      std::string seg = base;
      if (auto shortAttr = inst->getAttrOfType<StringAttr>("short_name"))
        seg = sanitizeId(shortAttr.getValue());
      std::string member = nt.unique(base + "__inst");

      // An external module runs its own edge handling: no clock-only inference.
      std::vector<char> clockOnlyIn(inst.getNumOperands(), 0);
      if (callee)
        for (unsigned i = 0; i < inst.getNumOperands(); ++i)
          clockOnlyIn[i] =
              argumentIsClockOnly(callee, i, mod, clockOnlyMemo) ? 1 : 0;

      unsigned idx = static_cast<unsigned>(instInfos.size());
      instIndex.try_emplace(inst.getOperation(), idx);
      instInfos.push_back(InstInfo{inst, callee, ext, std::move(member),
                                   std::move(seg), std::move(childType),
                                   std::move(inPorts), std::move(outPorts),
                                   std::move(clockOnlyIn)});
    }

    llvm::DenseMap<Operation *, SeqStateKind> seqMemo{};
    instHasSequentialCallee.reserve(instInfos.size());
    for (const auto &ii : instInfos) {
      instHasSequentialCallee.push_back(functionHasSequentialState(ii.callee, mod, seqMemo));
    }
  }

  // Medium fanout glue modules still explode into large TUs if they keep the
  // per-port versioned cache form. Prefer the exact packed-word cache once an
  // instance reaches moderate input width/count.

  {
    unsigned nmSeq = 0;
    for (auto mem : asyncMemNMs) {
      std::string instName = "am" + std::to_string(nmSeq++) + "_inst";
      if (auto nameAttr = mem.getName())
        instName = sanitizeId(*nameAttr);
      asyncMemNMInstName.try_emplace(mem.getOperation(), instName);
    }
  }

  assignInlinePrimDirtyBits();
  if (dirtyBits > 0) {
    os << "  // Runtime-owned dirty set: fused combs, then (no-topo path) the eval\n";
    os << "  // primitives on a fresh 64-bit word after the combs.\n";
    os << "  pyc::cpp::DirtyBitset<" << dirtyBits
       << "> _pyc_comb_dirty{};\n";
  }
  if (primsInline) {
    // Inputs of an eval primitive that no dirty bit covers (module inputs,
    // constants) are polled through snapshots, exactly like a comb.
    for (Operation *prim : inlinePrims) {
      unsigned k = combIndex.lookup(prim);
      for (auto [i, input] : primBoundaryInputs(primEvalInputs(prim)))
        os << "  " << cppType(input.getType()) << " _pyc_prim_" << k
           << "_input_" << i << "{};\n";
    }
    os << "\n";
  }

  os << "  static constexpr bool _pyc_has_fall = false";
  for (const InstInfo &ii : instInfos) {
    if (isClockedExt(ii))
      os << " || true";
    else if (!ii.ext)
      os << " || " << ii.childType << "::_pyc_has_fall";
  }
  os << ";\n";
  return success();
}

} // namespace cpp_emit
} // namespace pyc
