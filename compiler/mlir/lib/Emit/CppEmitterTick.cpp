#include "CppEmitterImpl.h"

using namespace mlir;

namespace pyc {
namespace cpp_emit {

LogicalResult CppFuncEmitter::emitTick() {
  // tick_sample/tick_commit: two-phase sequential update (hierarchy-aware).
  //
  // Large designs can produce enormous tick bodies (notably JanusBccBackendCompat), which
  // makes a single translation unit fragile and slow to compile. Split tick into helper
  // parts so --cpp-split=module can shard tick across multiple .cpp files.
  constexpr unsigned kTickChunk = 256;

  auto emitChildTick = [&](const InstInfo &ii, llvm::StringRef indent) {
    auto inst = ii.op;
    for (unsigned j = 0; j < inst.getNumOperands(); ++j)
      os << indent << ii.member << "->" << ii.inPorts[j] << " = "
         << (ii.ext && isa<pyc::ClockType>(inst.getOperand(j).getType())
                 ? std::string("pyc::cpp::Wire<1>(1u)")
                 : nt.get(inst.getOperand(j)))
         << ";\n";
    if (ii.ext)
      os << indent << ii.member << "->tick_sample();\n";
  };

  auto emitTickComputePart = [&](unsigned begin, unsigned end, unsigned partIdx) {
    os << "  inline void tick_part_" << partIdx << "() {\n";
    // Sub-modules (inputs + tick).
    for (unsigned i = begin; i < end && i < instInfos.size(); ++i)
      emitChildTick(instInfos[i], "    ");
    os << "  }\n\n";
  };

  auto emitTickCommitPart = [&](unsigned begin, unsigned end, unsigned partIdx) {
    os << "  inline void fire_part_" << partIdx << "() {\n";
    for (unsigned i = begin; i < end && i < instInfos.size(); ++i) {
      if (instInfos[i].ext)
        os << "    " << instInfos[i].member << "->tick_commit();\n";
      else if (i < instHasSequentialCallee.size() &&
               instHasSequentialCallee[i])
        os << "    pyc::cpp::ChildAccess::tick(*" << instInfos[i].member
           << ");\n";
    }
    os << "  }\n\n";
  };

  // Parallel path: one tiny method per instance, so the fork body stays a flat
  // switch and tick_sample/tick_commit can fork every submodule in one group
  // (next-state sampling and commit are independent per instance: each reads
  // only its own ports and its own inputs, and writes only its own state).
  auto emitTickInstanceMethods = [&](unsigned idx) {
    const auto &ii = instInfos[idx];
    os << "  inline void tick_inst_" << idx << "() {\n";
    emitChildTick(ii, "    ");
    os << "  }\n\n";
    os << "  inline void fire_inst_" << idx << "() {\n";
    if (ii.ext)
      os << "    " << ii.member << "->tick_commit();\n";
    else if (idx < instHasSequentialCallee.size() &&
             instHasSequentialCallee[idx])
      os << "    pyc::cpp::ChildAccess::tick(*" << ii.member << ");\n";
    os << "  }\n\n";
  };

  os << "private:\n";
  os << "  friend struct pyc::cpp::ChildAccess;\n";

  unsigned subParts = 0;
  if (!instInfos.empty()) {
    if (parallelInstances) {
      for (unsigned i = 0; i < instInfos.size(); ++i)
        emitTickInstanceMethods(i);
    } else {
      for (unsigned b = 0; b < instInfos.size(); b += kTickChunk)
        emitTickComputePart(b, std::min<unsigned>(static_cast<unsigned>(instInfos.size()), b + kTickChunk), subParts++);
      unsigned commitParts = 0;
      for (unsigned b = 0; b < instInfos.size(); b += kTickChunk)
        emitTickCommitPart(b, std::min<unsigned>(static_cast<unsigned>(instInfos.size()), b + kTickChunk), commitParts++);
    }
  }

  os << "  void tick_sample() {\n";
  if (!instInfos.empty()) {
    if (parallelInstances) {
      os << "    // Sub-modules: independent next-state sampling, forked.\n";
      os << "    pyc::cpp::ForkJoinPool<" << parallelThreads << ">::instance().run("
         << instInfos.size() << ", [&](unsigned _pyc_worker) {\n";
      os << "      switch (_pyc_worker) {\n";
      for (unsigned i = 0; i < instInfos.size(); ++i)
        os << "        case " << i << "u: tick_inst_" << i << "(); return;\n";
      os << "      }\n";
      os << "    });\n";
    } else {
      os << "    // Sub-modules.\n";
      for (unsigned i = 0; i < subParts; ++i)
        os << "    tick_part_" << i << "();\n";
    }
  }
  os << "    // Local sequential primitives.\n";
  // Call every edge-driven leaf. arg is the already-classified clock level,
  // so leaves never re-read the clock wire on the fast path.
  auto emitEdgeCall = [&](const char *method, llvm::StringRef indent,
                          const char *arg = nullptr) {
    for (auto r : regs)
      os << indent << nt.get(r.getQ()) << "_inst->" << method << "("
         << (arg ? arg : "") << ");\n";
    for (auto delay : delayLines)
      os << indent << nt.get(delay.getQ()) << "_inst->" << method << "("
         << (arg ? arg : "") << ");\n";
  };
  auto emitTapUpdates = [&](llvm::StringRef indent) -> LogicalResult {
    for (auto tap : delayTaps) {
      auto delay = tap.getLine().getDefiningOp<pyc::DelayLineOp>();
      auto depth = tap.getDepth();
      if (!delay || !depth)
        return tap.emitError("invalid delay tap source or depth");
      std::string tapExpr;
      if (auto idAttr = delay->getAttrOfType<IntegerAttr>("pyc.loop_id")) {
        // The tap's own depth indexes the stage, not the loop; the loop
        // key is (clock id, lane depth).
        if (auto da = delay.getDepth()) {
          const unsigned w = bitWidth(delay.getQ().getType());
          const int64_t key =
              idAttr.getValue().getSExtValue() * 256 +
              *da;
          auto it = delayLoopLines.find(key);
          if (it != delayLoopLines.end()) {
            long lane = 0;
            bool hit = false;
            for (pyc::DelayLineOp c : it->second) {
              if (c == delay) { hit = true; break; }
              ++lane;
            }
            if (hit)
              tapExpr = "delay_loop_" + std::to_string(key) +
                        ".lane_tap_next<" + std::to_string(w) + ">(" +
                        std::to_string(lane) + "u, " +
                        std::to_string(*depth) + "u)";
          }
        }
      }
      if (tapExpr.empty())
        tapExpr = nt.get(delay.getQ()) + "_inst->tap_next(" +
                  std::to_string(*depth) + "u)";
      os << indent << nt.get(tap.getTap()) << "_qNext = " << tapExpr << ";\n";
    }
    return success();
  };
  auto emitRiseLoopCompute = [&](llvm::StringRef indent) {
    for (unsigned rk = 0; rk < loopResetSignals.size(); ++rk) {
      bool hasPhased = llvm::any_of(phasedRegLoopIds, [&](int64_t loopId) {
        return phasedReset.lookup(loopId) == rk;
      });
      bool hasDelay = llvm::any_of(delayLoopIds, [&](int64_t dbk) {
        return delayReset.lookup(dbk) == rk;
      });
      if (!hasPhased && !hasDelay)
        continue;
      os << indent << "if (_pyc_rst_" << rk << ") {\n";
      for (int64_t loopId : phasedRegLoopIds)
        if (phasedReset.lookup(loopId) == rk)
          os << indent << "  " << regLoopName(loopId)
             << ".compute_reset(true);\n";
      for (int64_t dbk : delayLoopIds)
        if (delayReset.lookup(dbk) == rk)
          os << indent << "  delay_loop_" << dbk
             << ".compute_reset(true);\n";
      os << indent << "} else {\n";
      for (int64_t loopId : phasedRegLoopIds)
        if (phasedReset.lookup(loopId) == rk)
          os << indent << "  " << regLoopName(loopId)
             << ".compute_fast(true);\n";
      for (int64_t dbk : delayLoopIds)
        if (delayReset.lookup(dbk) == rk)
          os << indent << "  delay_loop_" << dbk
             << ".compute_fast(true);\n";
      os << indent << "}\n";
    }
  };
  if (!fusedRegLoopIds.empty())
    os << "    bool _pyc_fused_rise = true;\n";
  for (unsigned rk = 0; rk < loopResetSignals.size(); ++rk)
    os << "    bool _pyc_rst_" << rk << " = "
       << nt.get(loopResetSignals[rk]) << ".toBool();\n";
  emitRiseLoopCompute("    ");
  emitEdgeCall("tick_sample", "    ");
  if (failed(emitTapUpdates("    ")))
    return failure();
  if (fastEdge) {
    os << "    _pyc_seq_armed = true;\n";
    os << "    _pyc_commit_needed = true;\n";
  }
  for (auto fifo : fifos)
    os << "    " << nt.get(fifo.getInReady()) << "_inst.tick_sample();\n";
  for (auto mem : asyncMemNMs)
    os << "    " << asyncMemNMInstName.lookup(mem.getOperation())
       << "->tick_sample();\n";
  for (auto mem : syncMemNMs)
    os << "    " << syncMemNMInstName.lookup(mem.getOperation())
       << "->tick_sample();\n";
  for (auto fifo : asyncFifos)
    os << "    " << nt.get(fifo.getInReady()) << "_inst.tick_sample();\n";
  for (auto sync : cdcSyncs)
    os << "    " << nt.get(sync.getOut()) << "_inst.tick_sample();\n";
  if (!fusedRegLoopIds.empty()) {
    // Single-phase update for fused lanes: runs after every other element
    // sampled its inputs, so no compute stage can observe a fused q early.
    // Commit walks one registered loop table; per-loop marks, gate state and
    // wake fanout live in the loop objects instead of in tick_sample.
    os << "    if (_pyc_fused_rise) {\n";
    if (combs.empty()) {
      // No comb fanout: the wake table would be empty, and _pyc_comb_dirty is
      // not declared when the function has no combs. Commit directly.
      if (fusedResetSignals.size() == 1) {
        unsigned rk = fusedResetSignals[0];
        os << "      if (_pyc_rst_" << rk << ") {\n";
        for (int64_t loopId : fusedRegLoopIds)
          os << "        " << regLoopName(loopId)
             << ".direct_commit_reset();\n";
        os << "      } else {\n";
        for (int64_t loopId : fusedRegLoopIds)
          os << "        " << regLoopName(loopId)
             << ".direct_commit_fast();\n";
        os << "      }\n";
      } else {
        for (int64_t loopId : fusedRegLoopIds) {
          unsigned rk = fusedReset.lookup(loopId);
          os << "      if (_pyc_rst_" << rk << ") " << regLoopName(loopId)
             << ".direct_commit_reset(); else " << regLoopName(loopId)
             << ".direct_commit_fast();\n";
        }
      }
    } else {
      // Reset slow path: arm whole reset groups once per signal, then pick the
      // reset verb per visited loop; the fast path assumes reset inactive.
      os << "      const bool _pyc_fused_rst_slow = ";
      for (auto [i, rk] : llvm::enumerate(fusedResetSignals)) {
        if (i)
          os << " | ";
        os << "(_pyc_rst_" << rk << " | _pyc_fused_rst_cache_" << rk << ")";
      }
      os << ";\n";
      os << "      if (__builtin_expect(_pyc_fused_rst_slow, 0)) {\n";
      for (unsigned rk : fusedResetSignals) {
        std::vector<std::uint64_t> mask(pendingWords, 0);
        for (auto [job, loopId] : llvm::enumerate(fusedRegLoopIds))
          if (fusedReset.lookup(loopId) == rk)
            mask[job / 64u] |= std::uint64_t{1} << (job % 64u);
        os << "        if (_pyc_rst_" << rk << " | _pyc_fused_rst_cache_" << rk
           << ") {\n";
        for (unsigned w = 0; w < pendingWords; ++w)
          if (mask[w] != 0)
            os << "          _pyc_fused_pending[" << w << "u] |= 0x"
               << llvm::utohexstr(mask[w]) << "ull;\n";
        os << "        }\n";
        os << "        _pyc_fused_rst_cache_" << rk << " = _pyc_rst_" << rk
           << ";\n";
      }
      os << "        for (unsigned _pyc_fused_w = 0; _pyc_fused_w < "
         << pendingWords << "u; ++_pyc_fused_w) {\n";
      os << "          std::uint64_t _pyc_fused_bits = _pyc_fused_pending[_pyc_fused_w]"
         << (visitEvery ? " | _pyc_fused_visit[_pyc_fused_w]" : "") << ";\n";
      os << "          _pyc_fused_pending[_pyc_fused_w] = 0;\n";
      os << "          std::uint64_t _pyc_fused_rst_bits = ";
      for (auto [i, rk] : llvm::enumerate(fusedResetSignals)) {
        if (i)
          os << " | ";
        os << "(_pyc_rst_" << rk << " ? _pyc_fused_rst_mask_" << rk
           << "[_pyc_fused_w] : 0x0ull)";
      }
      os << ";\n";
      os << "          while (_pyc_fused_bits != 0) {\n";
      os << "            const unsigned _pyc_fused_b = static_cast<unsigned>(__builtin_ctzll(_pyc_fused_bits));\n";
      os << "            _pyc_fused_bits &= _pyc_fused_bits - 1;\n";
      os << "            if (_pyc_fused_rst_bits & (std::uint64_t{1} << _pyc_fused_b))\n";
      os << "              _pyc_fused_loops[_pyc_fused_w * 64u + _pyc_fused_b]->fused_commit_reset(_pyc_comb_dirty);\n";
      os << "            else\n";
      os << "              _pyc_fused_loops[_pyc_fused_w * 64u + _pyc_fused_b]->fused_commit_fast(_pyc_comb_dirty);\n";
      os << "          }\n";
      os << "        }\n";
      os << "      } else {\n";
      os << "        for (unsigned _pyc_fused_w = 0; _pyc_fused_w < "
         << pendingWords << "u; ++_pyc_fused_w) {\n";
      os << "          std::uint64_t _pyc_fused_bits = _pyc_fused_pending[_pyc_fused_w]"
         << (visitEvery ? " | _pyc_fused_visit[_pyc_fused_w]" : "") << ";\n";
      os << "          _pyc_fused_pending[_pyc_fused_w] = 0;\n";
      os << "          while (_pyc_fused_bits != 0) {\n";
      os << "            const unsigned _pyc_fused_b = static_cast<unsigned>(__builtin_ctzll(_pyc_fused_bits));\n";
      os << "            _pyc_fused_bits &= _pyc_fused_bits - 1;\n";
      os << "            _pyc_fused_loops[_pyc_fused_w * 64u + _pyc_fused_b]->fused_commit_fast(_pyc_comb_dirty);\n";
      os << "          }\n";
      os << "        }\n";
      os << "      }\n";
    }
    os << "    }\n";
  }
  os << "  }\n\n";

  os << "  void tick_commit() {\n";
  if (fastEdge)
    os << "    _pyc_seq_armed = false;\n";
  if (!instInfos.empty()) {
    if (parallelInstances) {
      os << "    // Sub-modules: independent commits, forked.\n";
      os << "    pyc::cpp::ForkJoinPool<" << parallelThreads << ">::instance().run("
         << instInfos.size() << ", [&](unsigned _pyc_worker) {\n";
      os << "      switch (_pyc_worker) {\n";
      for (unsigned i = 0; i < instInfos.size(); ++i)
        os << "        case " << i << "u: fire_inst_" << i << "(); return;\n";
      os << "      }\n";
      os << "    });\n";
    } else {
      os << "    // Sub-modules.\n";
      unsigned commitParts = (static_cast<unsigned>(instInfos.size()) + kTickChunk - 1) / kTickChunk;
      for (unsigned i = 0; i < commitParts; ++i)
        os << "    fire_part_" << i << "();\n";
    }
  }
  os << "    // Local sequential primitives.\n";
  auto emitCommitWake = [&](llvm::StringRef condition, Value output,
                            llvm::StringRef indent = "    ") {
    emitGuardedMetadataCombFanout(condition, output, os, *schedule, combIndex,
                                  nt, indent);
  };
  const bool gateLocalCommit = fastEdge;
  if (gateLocalCommit) {
    os << "    if (_pyc_commit_needed) {\n";
    os << "      _pyc_commit_needed = false;\n";
  }
  // DelayLoop commit: tail-dirty wakes q consumers, advanced wakes tap
  // consumers (every enabled edge shifts every tap).
  for (int64_t dbk : delayLoopIds) {
    std::string loop = "delay_loop_" + std::to_string(dbk);
    os << "    const auto &_pyc_dloop_res_" << dbk << " = " << loop
       << ".commit();\n";
    os << "    const auto &_pyc_dloop_tail_" << dbk
       << " = _pyc_dloop_res_" << dbk << ".tailDirty;\n";
    os << "    const auto &_pyc_dloop_adv_" << dbk
       << " = _pyc_dloop_res_" << dbk << ".advanced;\n";
    unsigned lane = 0;
    unsigned openWord = ~0u;
    for (pyc::DelayLineOp dl : delayLoopLines[dbk]) {
      const std::string condT = "((_pyc_dloop_tail_" + std::to_string(dbk) +
          "[" + std::to_string(lane >> 6) + "u] >> " +
          std::to_string(lane & 63) + "u) & 1u)";
      const std::string condA = "((_pyc_dloop_adv_" + std::to_string(dbk) +
          "[" + std::to_string(lane >> 6) + "u] >> " +
          std::to_string(lane & 63) + "u) & 1u)";
      const bool qWake = hasMetadataCombFanout(dl.getQ(), *schedule, combIndex);
      llvm::SmallVector<pyc::DelayTapOp> tapWakes;
      for (auto tap : delayTaps) {
        if (tap.getLine().getDefiningOp<pyc::DelayLineOp>() == dl &&
            hasMetadataCombFanout(tap.getTap(), *schedule, combIndex))
          tapWakes.push_back(tap);
      }
      if (qWake || !tapWakes.empty()) {
        const unsigned wordIdx = lane >> 6;
        if (openWord != wordIdx) {
          if (openWord != ~0u)
            os << "    }\n";
          const std::string word =
              std::to_string(dbk) + "[" + std::to_string(wordIdx) + "u]";
          os << "    if (_pyc_dloop_tail_" << word << " | _pyc_dloop_adv_" << word
             << ") {\n";
          openWord = wordIdx;
        }
        if (qWake)
          emitGuardedMetadataCombFanout(condT, dl.getQ(), os, *schedule,
                                        combIndex, nt, "      ");
        for (pyc::DelayTapOp tap : tapWakes)
          emitGuardedMetadataCombFanout(condA, tap.getTap(), os, *schedule,
                                        combIndex, nt, "      ");
      }
      ++lane;
    }
    if (openWord != ~0u)
      os << "    }\n";
  }
  // RegLoop commit: per-lane dirty bitmap keeps the change-driven wake as
  // precise as the per-reg path.
  for (int64_t loopId : phasedRegLoopIds) {
    std::string loop = regLoopName(loopId);
    llvm::SmallVector<unsigned> wakeOffsets;
    llvm::SmallVector<std::pair<unsigned, uint64_t>> wakeEntries;
    for (pyc::RegOp r : regLoopRegs[loopId]) {
      wakeOffsets.push_back(wakeEntries.size());
      collectFanoutWordMasks(r.getQ(), *schedule, combIndex, wakeEntries);
    }
    wakeOffsets.push_back(wakeEntries.size());
    if (wakeEntries.empty()) {
      os << "    " << loop << ".commit();\n";
      continue;
    }
    std::string wake = "_pyc_commit_wake_" + loop;
    const unsigned laneCount = wakeOffsets.size() - 1;
    if (wakeEntries.size() == laneCount) {
      os << "    static constexpr pyc::cpp::FlatLaneWake<" << laneCount
         << "> " << wake << "{{{";
      llvm::interleaveComma(wakeEntries, os, [&](const auto &e) {
        os << "{" << e.first << "u, 0x" << llvm::utohexstr(e.second)
           << "ull}";
      });
      os << "}}};\n";
    } else {
      os << "    static constexpr pyc::cpp::FusedLaneWake<" << laneCount
         << ", " << wakeEntries.size() << "> " << wake << "{{{";
      llvm::interleaveComma(wakeOffsets, os,
                            [&](unsigned o) { os << o << "u"; });
      os << "}},{{";
      llvm::interleaveComma(wakeEntries, os, [&](const auto &e) {
        os << "{" << e.first << "u, 0x" << llvm::utohexstr(e.second)
           << "ull}";
      });
      os << "}}};\n";
    }
    os << "    " << wake << ".apply(" << loop
       << ".commit(), _pyc_comb_dirty);\n";
  }
  for (auto r : regs) {
    std::string key = nt.get(r.getQ()) + "_inst";
    if (!hasMetadataCombFanout(r.getQ(), *schedule, combIndex)) {
      os << "    " << key << "->tick_commit();\n";
      continue;
    }
    std::string changed = "_pyc_commit_changed_" + key;
    os << "    const bool " << changed << " = " << key
       << "->tick_commit();\n";
    emitCommitWake(changed, r.getQ());
  }
  for (auto delay : delayLines) {
    std::string key = nt.get(delay.getQ()) + "_inst";
    std::string changed = "_pyc_commit_changed_" + key;
    // Two wake domains: tail-`q` consumers re-evaluate only when the tail
    // changes, while tap consumers must wake on every advanced edge (each
    // enabled edge shifts every tap) even when the tail repeats.
    std::string advanced = "_pyc_commit_advanced_" + key;
    const bool qWake = hasMetadataCombFanout(delay.getQ(), *schedule, combIndex);
    llvm::SmallVector<pyc::DelayTapOp> tapWakes;
    for (auto tap : delayTaps) {
      if (tap.getLine() == delay.getQ() &&
          hasMetadataCombFanout(tap.getTap(), *schedule, combIndex))
        tapWakes.push_back(tap);
    }
    if (!qWake && tapWakes.empty()) {
      os << "    " << key << "->tick_commit();\n";
      continue;
    }
    if (!tapWakes.empty()) {
      os << "    const bool " << advanced << " = " << key << "->has_pending();\n";
    }
    if (qWake) {
      os << "    const bool " << changed << " = " << key << "->tick_commit();\n";
      emitCommitWake(changed, delay.getQ());
    } else {
      os << "    " << key << "->tick_commit();\n";
    }
    for (pyc::DelayTapOp tap : tapWakes)
      emitCommitWake(advanced, tap.getTap());
  }
  if (gateLocalCommit)
    os << "    }\n";
  for (auto fifo : fifos) {
    std::string key = nt.get(fifo.getInReady()) + "_inst";
    std::string changed = "_pyc_commit_changed_" + key;
    os << "    const auto " << changed << " = " << key
       << ".tick_commit();\n";
    os << "    if (" << changed << " != 0) " << key << ".eval();\n";
    emitCommitWake(changed + " & decltype(" + key +
                       ")::kInReadyChanged",
                   fifo.getInReady());
    emitCommitWake(changed + " & decltype(" + key +
                       ")::kOutValidChanged",
                   fifo.getOutValid());
    emitCommitWake(changed + " & decltype(" + key +
                       ")::kOutDataChanged",
                   fifo.getOutData());
  }
  // A memory with nothing staged by the edge publishes nothing at commit.
  for (auto mem : asyncMemNMs) {
    std::string key = asyncMemNMInstName.lookup(mem.getOperation());
    std::string changed = "_pyc_commit_changed_" + key;
    bool anyWake = false;
    for (Value rd : mem.getRdatas())
      anyWake |= hasMetadataCombFanout(rd, *schedule, combIndex);
    if (!anyWake) {
      os << "    if (" << key << "->has_pending()) " << key << "->tick_commit();\n";
      continue;
    }
    os << "    if (" << key << "->has_pending()) {\n";
    os << "      const auto " << changed << " = " << key
       << "->tick_commit();\n";
    for (auto [i, rd] : llvm::enumerate(mem.getRdatas()))
      emitCommitWake(changed + " & (std::remove_reference_t<decltype(*" + key +
                         ")>::change_mask_t{1} << " + std::to_string(i) + ")",
                     rd, "      ");
    os << "    }\n";
  }
  for (auto mem : syncMemNMs) {
    std::string key = syncMemNMInstName.lookup(mem.getOperation());
    std::string changed = "_pyc_commit_changed_" + key;
    bool anyWake = false;
    for (Value rd : mem.getRdatas())
      anyWake |= hasMetadataCombFanout(rd, *schedule, combIndex);
    if (!anyWake) {
      os << "    if (" << key << "->has_pending()) " << key << "->tick_commit();\n";
      continue;
    }
    os << "    if (" << key << "->has_pending()) {\n";
    os << "      const auto " << changed << " = " << key
       << "->tick_commit();\n";
    for (auto [i, rd] : llvm::enumerate(mem.getRdatas()))
      emitCommitWake(changed + " & (std::remove_reference_t<decltype(*" + key +
                         ")>::change_mask_t{1} << " + std::to_string(i) + ")",
                     rd, "      ");
    os << "    }\n";
  }
  for (auto fifo : asyncFifos) {
    std::string key = nt.get(fifo.getInReady()) + "_inst";
    std::string changed = "_pyc_commit_changed_" + key;
    const bool anyWake =
        hasMetadataCombFanout(fifo.getInReady(), *schedule, combIndex) ||
        hasMetadataCombFanout(fifo.getOutValid(), *schedule, combIndex) ||
        hasMetadataCombFanout(fifo.getOutData(), *schedule, combIndex);
    if (!anyWake) {
      os << "    " << key << ".tick_commit();\n";
      continue;
    }
    os << "    const auto " << changed << " = " << key
       << ".tick_commit();\n";
    emitCommitWake(changed + " & decltype(" + key +
                       ")::kInReadyChanged",
                   fifo.getInReady());
    emitCommitWake(changed + " & decltype(" + key +
                       ")::kOutValidChanged",
                   fifo.getOutValid());
    emitCommitWake(changed + " & decltype(" + key +
                       ")::kOutDataChanged",
                   fifo.getOutData());
  }
  for (auto sync : cdcSyncs) {
    std::string key = nt.get(sync.getOut()) + "_inst";
    std::string changed = "_pyc_commit_changed_" + key;
    if (!hasMetadataCombFanout(sync.getOut(), *schedule, combIndex)) {
      os << "    " << key << ".tick_commit();\n";
      continue;
    }
    os << "    const bool " << changed << " = " << key
       << ".tick_commit();\n";
    emitCommitWake(changed, sync.getOut());
  }
  if (!instInfos.empty()) {
    os << "    // Force re-eval on next eval() only for stateful sub-modules.\n";
    for (unsigned i = 0; i < instInfos.size(); ++i) {
      if (i < instHasSequentialCallee.size() && instHasSequentialCallee[i]) {
        os << "    " << instInfos[i].member << "_eval_cache_valid = false;\n";
        // Its internal state moved with no input change: wake its dirty bit.
        if (primsInline)
          os << "    _pyc_comb_dirty.mark(" << combIndex.lookup(instInfos[i].op.getOperation())
             << "u);\n";
      }
    }
  }
	  os << "  }\n\n";

  os << "  void tick_fall() {\n";
  for (const InstInfo &ii : instInfos) {
    pyc::InstanceOp inst = ii.op;
    if (isClockedExt(ii)) {
      for (unsigned j = 0; j < inst.getNumOperands(); ++j)
        os << "    " << ii.member << "->" << ii.inPorts[j] << " = "
           << (isa<pyc::ClockType>(inst.getOperand(j).getType())
                   ? std::string("pyc::cpp::Wire<1>(0u)")
                   : nt.get(inst.getOperand(j)))
           << ";\n";
      os << "    " << ii.member << "->tick_sample();\n";
      os << "    " << ii.member << "->tick_commit();\n";
      os << "    " << ii.member << "_eval_cache_valid = false;\n";
    } else if (!ii.ext) {
      os << "    if constexpr (" << ii.childType << "::_pyc_has_fall) {\n";
      os << "      pyc::cpp::ChildAccess::tick_fall(*" << ii.member << ");\n";
      os << "      " << ii.member << "_eval_cache_valid = false;\n";
      os << "    }\n";
    }
  }
  os << "  }\n\n";

	  os << "public:\n";
  os << "  void step() {\n";
  os << "    eval();\n";
	  os << "    tick_sample();\n";
	  os << "    tick_commit();\n";
	  os << "    eval();\n";
  os << "    if constexpr (_pyc_has_fall) {\n";
  os << "      tick_fall();\n";
  os << "      eval();\n";
  os << "    }\n";
	  os << "  }\n\n";

	  os << "};\n\n";
  return success();
}

} // namespace cpp_emit
} // namespace pyc
