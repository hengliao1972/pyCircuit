#include "CppEmitterImpl.h"

using namespace mlir;

namespace pyc {
namespace cpp_emit {

LogicalResult CppFuncEmitter::emitHeaderAndPorts() {
  structName = sanitizeId(f.getSymName());
  os << "struct " << structName << " {\n";
  os << "  static constexpr const char *_pyc_change_schedule_schema = \""
     << kChangeScheduleSchema << "\";\n";
  os << "  static constexpr unsigned _pyc_change_schedule_node_count = "
     << schedule->nodes.size() << "u;\n";
  os << "  static constexpr std::array<unsigned, " << schedule->nodes.size()
     << "> _pyc_change_schedule_rank{{";
  llvm::interleaveComma(schedule->nodes, os, [&](const EmissionScheduleNode &node) {
    os << node.rank << "u";
  });
  os << "}};\n";
  os << "  static constexpr std::array<unsigned, " << schedule->nodes.size()
     << "> _pyc_change_schedule_slot{{";
  llvm::interleaveComma(schedule->nodes, os, [&](const EmissionScheduleNode &node) {
    os << node.slot << "u";
  });
  os << "}};\n\n";

  // Ports.
  inNames.reserve(f.getNumArguments());
  inCanon.reserve(f.getNumArguments());
  outNames.reserve(f.getNumResults());
  outCanon.reserve(f.getNumResults());
  for (auto [i, arg] : llvm::enumerate(f.getArguments())) {
    inCanon.push_back(getPortCanonicalFieldPath(f, i, /*isResult=*/false));
    std::string name = nt.unique(getPortName(f, i, /*isResult=*/false));
    inNames.push_back(name);
    nt.names.try_emplace(arg, name);
    os << "  " << cppType(arg.getType()) << " " << name << "{};\n";
  }
  for (unsigned i = 0; i < f.getNumResults(); ++i) {
    outCanon.push_back(getPortCanonicalFieldPath(f, i, /*isResult=*/true));
    std::string name = nt.unique(getPortName(f, i, /*isResult=*/true));
    outNames.push_back(name);
    os << "  " << cppType(f.getResultTypes()[i]) << " " << name << "{};\n";
  }
  os << "\n";

  // Internal wires for op results (including inside pyc.comb regions).
  struct Decl {
    std::string name;
    Type ty;
  };
  std::vector<Decl> decls;
  decls.reserve(256);
  f.walk([&](Operation *op) {
    for (Value r : op->getResults()) {
      if (getValueCppStorage(r) != CppStorageKind::Struct)
        continue;
      decls.push_back(Decl{nt.get(r), r.getType()});
    }
  });
  std::sort(decls.begin(), decls.end(), [](const Decl &a, const Decl &b) { return a.name < b.name; });
  for (const Decl &d : decls)
    os << "  " << cppType(d.ty) << " " << d.name << "{};\n";
  os << "\n";
  return success();
}

LogicalResult CppFuncEmitter::emitMembers() {
	  if (!instInfos.empty()) {
	    os << "  // Sub-modules.\n";
	    for (const auto &ii : instInfos) {
	      // Decision 0012: Parent SimObjects own children via unique_ptr.
	      // An external module binds a user class named after the ext symbol.
	      os << "  std::unique_ptr<" << ii.childType << "> " << ii.member
	         << " = std::make_unique<" << ii.childType << ">();\n";
	    }
	    os << "\n";

    os << "  // Sub-module eval cache (default-on in C++; can be disabled with\n";
    os << "  // -DPYC_DISABLE_INSTANCE_EVAL_CACHE).\n";
    for (const auto &ii : instInfos) {
      auto inst = ii.op;
      os << "  bool " << ii.member << "_eval_cache_valid = false;\n";
      if (usePackedInstanceEvalCache(ii)) {
        os << "  std::array<std::uint64_t, " << instancePackedCacheWordCount(ii) << "> " << ii.member
           << "_eval_cache_words{};\n";
      } else {
        for (unsigned i = 0; i < inst.getNumOperands(); ++i) {
          if (i < ii.clockOnlyIn.size() && ii.clockOnlyIn[i])
            continue;
          std::string cacheName = ii.member + "_eval_cache_in_" + std::to_string(i);
          unsigned inW = bitWidth(inst.getOperand(i).getType());
          os << "  " << cppType(inst.getOperand(i).getType()) << " " << cacheName << "{};\n";
          os << "  std::uint64_t " << ii.member << "_eval_cache_in_ver_" << i << " = 1ull;\n";
          os << "  std::uint64_t " << ii.member << "_eval_cache_in_seen_ver_" << i << " = 0ull;\n";
          if (inW <= 64)
            os << "  std::uint64_t " << ii.member << "_eval_cache_in_fp_" << i << " = 0ull;\n";
        }
      }
    }
    os << "\n";
  }

    struct NamedProbeInfo {
      std::string fieldPath;
      std::string cppValue;
      std::string cppRegInst;
      std::string cppRegNext;
      unsigned width = 0;
      unsigned stateLsb = 0;
      unsigned stateStorageWidth = 0;
      bool isReg = false;
      Type type;
    };

    // Decision 0003 / 0051-0052: infer probe kind for ports and named internal
    // objects. Packed state extracts retain the logical lane's q/pending view.
    std::vector<bool> outIsReg(f.getNumResults(), false);
    std::vector<std::optional<StateStorageSource>> outRegQ(f.getNumResults());
    std::vector<NamedProbeInfo> namedProbes;
    if (!f.isDeclaration()) {
      auto ret = dyn_cast_or_null<func::ReturnOp>(f.getBody().front().getTerminator());
      if (!ret)
        return f.emitError("missing return");
      for (unsigned i = 0; i < f.getNumResults() && i < ret.getNumOperands(); ++i)
        outRegQ[i] = findStateStorageSource(ret.getOperand(i));
      for (unsigned i = 0; i < f.getNumResults(); ++i)
        outIsReg[i] = static_cast<bool>(outRegQ[i]);

      llvm::StringSet<> seenNamedFields;
      f.walk([&](Operation *op) {
        // Cycle-balance names are compiler temporaries, not stable user probes.
        if (auto generated = op->getAttrOfType<StringAttr>("pyc.generated");
            generated && generated.getValue() == "cycle_balance")
          return;
        auto nameAttr = op->getAttrOfType<StringAttr>("pyc.name");
        if (!nameAttr || op->getNumResults() != 1)
          return;
        if (auto lazy = op->getAttrOfType<BoolAttr>("pyc.observe_lazy");
            lazy && lazy.getValue())
          return;
        Value value = op->getResult(0);
        if (getValueCppStorage(value) == CppStorageKind::Local)
          return;
        unsigned width = bitWidth(value.getType());
        if (width == 0)
          return;
        std::string fieldPath = nameAttr.getValue().str();
        if (!seenNamedFields.insert(fieldPath).second)
          return;
        auto regQ = findStateStorageSource(value);
        std::string regInst;
        std::string regNext;
        if (regQ) {
          // RegLoop lanes carry the pending/qNext storage for their reg.
          pyc::RegOp srcReg;
          if (!regQ->tap) {
            Value qVal = regQ->q;
            if (auto *def = qVal.getDefiningOp())
              if (auto alias = dyn_cast<pyc::AliasOp>(def))
                qVal = alias.getOperand();
            if (auto *d2 = qVal.getDefiningOp())
              srcReg = dyn_cast<pyc::RegOp>(d2);
          }
          if (srcReg) {
            auto pn = probePendingNext(srcReg);
            regInst = pn.first;   // full `&expr` text
            regNext = pn.second;
          } else if (auto srcDelayOnly =
                         dyn_cast<pyc::DelayLineOp>(regQ->storage)) {
            // Looped/unlooped delay tail probe (no tap indirection).
            auto [dinst, dpend, dnext] = delayBinding(srcDelayOnly);
            if (dinst.empty()) {
              regInst = dpend;
              regNext = dnext;
            } else {
              regInst = "&" + dpend;
              regNext = "&" + dnext;
            }
          } else if (regQ->tap) {
            // Delay-tap probe: pending lives on the source delay; route
            // through DelayLoop when looped (TapView static, pointer text).
            if (auto srcDelay = regQ->tap.getDefiningOp<pyc::DelayLineOp>()) {
              auto [dinst, dpend, dnext] = delayBinding(srcDelay);
              if (dinst.empty()) {
                regInst = dpend;  // looped accessor (pointer, no &)
              } else {
                regInst = "&" + dpend;
              }
            } else {
              regInst = "&" + nt.get(regQ->q) + "_inst->pending";
            }
            regNext = "&" + nt.get(regQ->tap) + "_qNext";
          } else {
            regInst = "&" + nt.get(regQ->q) + "_inst->pending";
            regNext = "&" + nt.get(regQ->q) + "_inst->qNext";
          }
        }
        namedProbes.push_back(NamedProbeInfo{
            fieldPath,
            nt.get(value),
            regInst,
            regNext,
            width,
            regQ ? regQ->lsb : 0,
            regQ ? bitWidth(regQ->q.getType()) : 0,
            static_cast<bool>(regQ),
            value.getType(),
        });
      });
      std::sort(namedProbes.begin(), namedProbes.end(), [](const NamedProbeInfo &a, const NamedProbeInfo &b) {
        return a.fieldPath < b.fieldPath;
      });
    }
    // DFX trace registration (Decision 0145).
	  os << "  template <typename TbT, typename EnabledInstT, typename EnabledSigT>\n";
	  os << "  void pyc_trace_vcd(TbT &tb, const std::string &prefix, EnabledInstT &&enabledInst, EnabledSigT &&enabledSig) {\n";
	  os << "    std::string inst = pyc::cpp::shortenInstancePath(prefix);\n";
	  os << "    auto trace_port = [&](auto &sig, const char *leaf) {\n";
    os << "      std::string p = inst;\n";
    // Decision 0023: canonical_path uses <instance_path>:<field_path>.
    os << "      p += \":\";\n";
    os << "      p += leaf;\n";
    os << "      if (enabledSig(p)) tb.vcdTrace(sig, p);\n";
	  os << "    };\n";
	  for (unsigned i = 0; i < inNames.size(); ++i)
	    os << "    trace_port(" << inNames[i] << ", " << cppStringLiteral(inCanon[i]) << ");\n";
	  for (unsigned i = 0; i < outNames.size(); ++i)
	    os << "    trace_port(" << outNames[i] << ", " << cppStringLiteral(outCanon[i]) << ");\n";
	  for (const auto &named : namedProbes)
	    os << "    trace_port(" << named.cppValue << ", "
	       << cppStringLiteral(named.fieldPath) << ");\n";
	  if (!instInfos.empty()) {
	    os << "    auto trace_child = [&](auto &child, const char *seg) {\n";
	    os << "      std::string full = prefix;\n";
	    os << "      full += \".\";\n";
      os << "      full += seg;\n";
      os << "      std::string inst_path = pyc::cpp::shortenInstancePath(full);\n";
      os << "      if (enabledInst(inst_path) && child) child->pyc_trace_vcd(tb, full, enabledInst, enabledSig);\n";
      os << "    };\n";
      for (const auto &ii : instInfos) {
        if (!ii.ext) {
          os << "    trace_child(" << ii.member << ", \"" << ii.seg << "\");\n";
          continue;
        }
        // External black box: its port names live in the IR, so this module
        // traces them directly instead of calling into the user class.
        os << "    {\n";
        os << "      std::string f = prefix + \".\" + \"" << ii.seg << "\";\n";
        os << "      std::string ip = pyc::cpp::shortenInstancePath(f);\n";
        os << "      if (enabledInst(ip)) {\n";
        for (unsigned p = 0; p < ii.inPorts.size() + ii.outPorts.size(); ++p) {
          const std::string &port = p < ii.inPorts.size()
                                        ? ii.inPorts[p]
                                        : ii.outPorts[p - ii.inPorts.size()];
          os << "        if (enabledSig(ip + \":" << port << "\")) tb.vcdTrace("
             << ii.member << "->" << port << ", ip + \":" << port << "\");\n";
        }
        os << "      }\n";
        os << "    }\n";
      }
    }
	  os << "  }\n\n";

	  // ProbeRegistry registration (Decisions 0004, 0018-0021).
	  os << "  void pyc_register_probes(pyc::cpp::ProbeRegistry &reg, const std::string &prefix) {\n";
	  os << "    std::string inst = pyc::cpp::shortenInstancePath(prefix);\n";
	  os << "    auto reg_path = [&](const char *leaf) {\n";
	  os << "      std::string p = inst;\n";
	  // Decision 0023: canonical_path uses <instance_path>:<field_path>.
	  os << "      p += \":\";\n";
	  os << "      p += leaf;\n";
	  os << "      return p;\n";
	  os << "    };\n";
		  for (auto [i, arg] : llvm::enumerate(f.getArguments())) {
		    unsigned w = bitWidth(arg.getType());
		    if (w == 0)
		      return f.emitError("invalid input port width for ProbeRegistry: ") << getPortCanonicalFieldPath(f, i, /*isResult=*/false);
		    emitWireProbes(os, arg.getType(), w, inCanon[static_cast<unsigned>(i)], inNames[static_cast<unsigned>(i)]);
		  }
		  for (unsigned i = 0; i < f.getNumResults(); ++i) {
		    unsigned w = bitWidth(f.getResultTypes()[i]);
		    if (w == 0)
		      return f.emitError("invalid output port width for ProbeRegistry: ") << getPortCanonicalFieldPath(f, i, /*isResult=*/true);
		    if (outIsReg[i]) {
		      const auto &source = *outRegQ[i];
		      const unsigned storageWidth = bitWidth(source.q.getType());
		      // Resolve the owning pyc.reg (if any) for RegLoop lane bindings.
		      pyc::RegOp srcReg;
		      if (!source.tap) {
		        Value qVal = source.q;
		        if (auto *def = qVal.getDefiningOp())
		          if (auto alias = dyn_cast<pyc::AliasOp>(def))
		            qVal = alias.getOperand();
		        if (auto *d2 = qVal.getDefiningOp())
		          srcReg = dyn_cast<pyc::RegOp>(d2);
		      }
		      std::string refP, refN;
		      std::string pendBase = nt.get(source.q) + "_inst->pending";
		      std::string nextBase = source.tap
		                                         ? (nt.get(source.tap) + "_qNext")
		                                         : (nt.get(source.q) + "_inst->qNext");
		      if (srcReg) {
		        auto pn = probePendingNext(srcReg);
		        pendBase = pn.first;
		        nextBase = pn.second;
		      } else if (auto tailDelay =
		                     dyn_cast<pyc::DelayLineOp>(source.storage)) {
		        auto [dinst, dpend, dnext] = delayBinding(tailDelay);
		        if (dinst.empty()) {
		          pendBase = dpend;
		          nextBase = dnext;
		        }
		      } else if (source.tap) {
		        if (auto srcDelay = dyn_cast<pyc::DelayLineOp>(source.storage)) {
		          auto [dinst, dpend, dnext] = delayBinding(srcDelay);
		          if (dinst.empty()) {
		            pendBase = dpend;  // looped accessor (pointer)
		            nextBase = "&" + nt.get(source.tap) + "_qNext";
		            nextBase = dnext;  // looped qNext accessor (pointer)
		          }
		        }
		      }
		      const auto pendNext = std::pair<std::string, std::string>{pendBase, nextBase};
		      const bool looped = pendNext.first.rfind("reg_loop_", 0) == 0 ||
		                              pendNext.first.rfind("delay_loop_", 0) == 0;
		      // RegLoop lanes report q as write data: sample their Write event
		      // after commit. Delay lanes keep the pre-transfer qNext view.
		      const bool regPost = pendNext.first.rfind("reg_loop_", 0) == 0;
		      refP = looped ? pendNext.first : "&" + pendNext.first;
		      refN = looped ? pendNext.second : "&" + pendNext.second;
		      if (source.lsb != 0 || storageWidth != w) {
			        os << "    reg.addRegSlice<" << w << ", " << storageWidth
			           << ">(reg_path(" << cppStringLiteral(outCanon[i]) << "), &"
			           << outNames[i] << ", " << refP << ", "
                       << refN
                       << ", " << source.lsb << "u, "
                       << (regPost ? "true" : "false") << ");\n";
			      } else {
			        os << "    reg.addReg<" << w << ">(reg_path(" << cppStringLiteral(outCanon[i]) << "), &" << outNames[i]
			           << ", " << refP << ", "
                       << refN << ", " << (regPost ? "true" : "false")
                       << ");\n";
		      }
		    } else {
		      emitWireProbes(os, f.getResultTypes()[i], w, outCanon[i], outNames[i]);
		    }
		  }
      for (const auto &named : namedProbes) {
        if (named.isReg) {
          const bool loopedN = named.cppRegInst.rfind("reg_loop_", 0) == 0 ||
                       named.cppRegInst.rfind("delay_loop_", 0) == 0;
          const bool namedPost = named.cppRegInst.rfind("reg_loop_", 0) == 0;
          if (named.stateLsb != 0 ||
              named.stateStorageWidth != named.width) {
            os << "    reg.addRegSlice<" << named.width << ", "
               << named.stateStorageWidth << ">(reg_path("
               << cppStringLiteral(named.fieldPath) << "), &"
               << named.cppValue << ", "
               << (loopedN ? named.cppRegInst : "&" + named.cppRegInst)
               << ", " << named.cppRegNext << ", "
               << named.stateLsb << "u, "
               << (namedPost ? "true" : "false") << ");\n";
          } else {
            os << "    reg.addReg<" << named.width << ">(reg_path("
               << cppStringLiteral(named.fieldPath) << "), &"
               << named.cppValue << ", "
               << (loopedN ? named.cppRegInst : "&" + named.cppRegInst)
               << ", " << named.cppRegNext << ", "
               << (namedPost ? "true" : "false") << ");\n";
          }
        } else {
          emitWireProbes(os, named.type, named.width, named.fieldPath, named.cppValue);
        }
      }
      llvm::StringSet<> emittedNamed;
      for (const auto &named : namedProbes)
        emittedNamed.insert(named.fieldPath);
      auto emitLazySlices = [&](Operation *storage, Value q) -> LogicalResult {
        auto slices = storage->getAttrOfType<ArrayAttr>("pyc.lazy_probe_slices");
        if (!slices)
          return success();
        const unsigned storageWidth = bitWidth(q.getType());
        if (storageWidth == 0)
          return storage->emitError("lazy probe storage has empty width");
        const std::string inst = nt.get(q) + "_inst";
        // RegLoop lane bindings when the storage is a looped reg's q: the q
        // wire address is shared with the loop lane, so only pending/qNext
        // switch to the loop accessors.
        std::string pendText = "&" + inst + "->pending";
        std::string nextText = "&" + inst + "->qNext";
        std::string qText = "&" + inst + "->q";
        {
          Value qVal = q;
          if (auto *def = qVal.getDefiningOp())
            if (auto alias = dyn_cast<pyc::AliasOp>(def))
              qVal = alias.getOperand();
          if (auto *d2 = qVal.getDefiningOp()) {
            if (auto srcReg = dyn_cast<pyc::RegOp>(d2)) {
              auto pn = probePendingNext(srcReg);
              if (pn.first.rfind("reg_loop_", 0) == 0) {
                pendText = pn.first;
                nextText = "&" + nt.get(q);
                qText = "&" + nt.get(q);
              }
            } else if (auto srcDelay = dyn_cast<pyc::DelayLineOp>(d2)) {
              // A fused delay line has no per-object instance to point at, so the
              // probe binds to the emitted tap wire plus the DelayLoop lane.
              auto [dinst, dpend, dnext] = delayBinding(srcDelay);
              if (dinst.empty()) {
                qText = "&" + nt.get(q);
                pendText = dpend;
                nextText = dnext;
              }
            }
          }
        }
        for (Attribute item : slices) {
          auto dict = dyn_cast<DictionaryAttr>(item);
          if (!dict)
            return storage->emitError("invalid pyc.lazy_probe_slices entry");
          auto name = dict.getAs<StringAttr>("name");
          auto lsbAttr = dict.getAs<IntegerAttr>("lsb");
          auto widthAttr = dict.getAs<IntegerAttr>("width");
          auto tapAttr = dict.getAs<IntegerAttr>("tap_depth");
          if (!name || name.getValue().empty() || !lsbAttr || !widthAttr)
            return storage->emitError("lazy probe slice requires name/lsb/width");
          const std::string field = name.getValue().str();
          if (!emittedNamed.insert(field).second)
            continue;
          const unsigned width = static_cast<unsigned>(widthAttr.getInt());
          const unsigned lsb = static_cast<unsigned>(lsbAttr.getInt());
          const int64_t tapDepth = tapAttr ? tapAttr.getInt() : -1;
          if (width == 0)
            return storage->emitError("lazy probe slice has empty width: ")
                   << field;
          if (tapDepth >= 0) {
            // Bind write-next to this stage's own qNext (emitTapUpdates writes
            // per-tap _qNext wires); the delay line's inst->qNext is stage 0.
            pyc::DelayTapOp matchingTap;
            for (auto tap : delayTaps) {
              if (tap.getLine() != q)
                continue;
              auto d = tap.getDepth();
              if (d && static_cast<int64_t>(*d) == tapDepth) {
                matchingTap = tap;
                break;
              }
            }
            std::string tapWriteNext;
            // Looped detection for the fallback write-next.
            std::string loopPend;
            std::string loopQNext;
            std::string tapViewRef;
            std::string tapLane;
            {
              Value qv = q;
              if (auto *def = qv.getDefiningOp())
                if (auto alias = dyn_cast<pyc::AliasOp>(def))
                  qv = alias.getOperand();
              if (auto *d2 = qv.getDefiningOp())
                if (auto srcDelay = dyn_cast<pyc::DelayLineOp>(d2)) {
                  auto [dinst, dpend, dnext] = delayBinding(srcDelay);
                  if (dinst.empty()) {
                    if (auto idAttr = srcDelay->getAttrOfType<IntegerAttr>(
                            "pyc.loop_id")) {
                      const int64_t raw = idAttr.getValue().getSExtValue();
                      const unsigned dw = bitWidth(srcDelay.getQ().getType());
                      if (auto da = srcDelay.getDepth()) {
                        const int64_t key = raw * 256 +
                                            *da;
                        if (auto it = delayLoopLines.find(key);
                            it != delayLoopLines.end()) {
                          long lane = 0;
                          for (pyc::DelayLineOp c : it->second) {
                            if (c == srcDelay)
                              break;
                            ++lane;
                          }
                          const std::string loop =
                              "delay_loop_" + std::to_string(key);
                          loopPend = loop + ".lane_pending(" +
                                     std::to_string(lane) + "u)";
                          loopQNext = "reinterpret_cast<pyc::cpp::Wire<" +
                                      std::to_string(dw) + "> *>(" + loop +
                                      ".lane_qnext_raw(" +
                                      std::to_string(lane) + "u))";
                          tapViewRef = "&" + loop;
                          tapLane = std::to_string(lane) + "u";
                        }
                      }
                    }
                  }
                }
            }
            if (matchingTap)
              tapWriteNext = "&" + nt.get(matchingTap.getTap()) + "_qNext";
            else if (!loopQNext.empty())
              tapWriteNext = loopQNext;
            else
              tapWriteNext = "&" + inst + "->qNext";
            if (tapViewRef.empty()) {
              tapViewRef = inst;
              if (loopPend.empty())
                loopPend = "&" + inst + "->pending";
            }
            // Looped source delay: register the loop lane directly (tap reads
            // go through DelayLoop::lane_tap), with write-intent from the
            // loop lane; per-object delays keep the DelayInst argument.
            const bool looped = !tapLane.empty();
            if (lsb == 0 && width == storageWidth) {
              if (looped)
                os << "    reg.addDelayLoopTap<" << width << ">(reg_path("
                   << cppStringLiteral(field) << "), " << tapViewRef << ", "
                   << tapLane << ", " << tapDepth << "u, "
                   << (loopPend.empty() ? ("&" + inst + "->pending") : loopPend)
                   << ", " << tapWriteNext << ");\n";
              else
                os << "    reg.addRegLazyTap<" << width << ">(reg_path("
                   << cppStringLiteral(field) << "), " << tapViewRef << ", "
                   << tapDepth << "u, "
                   << (loopPend.empty() ? ("&" + inst + "->pending") : loopPend)
                   << ", " << tapWriteNext << ");\n";
            } else {
              if (looped)
                os << "    reg.addDelayLoopTapSlice<" << width << ", "
                   << storageWidth << ">(reg_path(" << cppStringLiteral(field)
                   << "), " << tapViewRef << ", " << tapLane << ", "
                   << tapDepth << "u, " << lsb << "u, "
                   << (loopPend.empty() ? ("&" + inst + "->pending") : loopPend)
                   << ", " << tapWriteNext << ");\n";
              else
                os << "    reg.addRegLazyTapSlice<" << width << ", "
                   << storageWidth << ">(reg_path(" << cppStringLiteral(field)
                   << "), " << tapViewRef << ", " << tapDepth << "u, " << lsb
                   << "u, "
                   << (loopPend.empty() ? ("&" + inst + "->pending") : loopPend)
                   << ", " << tapWriteNext << ");\n";
            }
            continue;
          }
          const bool lazyPost = pendText.rfind("reg_loop_", 0) == 0;
          if (lsb == 0 && width == storageWidth) {
            os << "    reg.addReg<" << width << ">(reg_path("
               << cppStringLiteral(field) << "), " << qText << ", "
               << pendText << ", " << nextText << ", "
               << (lazyPost ? "true" : "false") << ");\n";
            continue;
          }
          os << "    reg.addRegLazySlice<" << width << ", " << storageWidth
             << ">(reg_path(" << cppStringLiteral(field) << "), " << qText
             << ", " << lsb << "u, " << pendText << ", " << nextText << ", "
             << (lazyPost ? "true" : "false") << ");\n";
        }
        return success();
      };
      bool lazyFailed = false;
      f.walk([&](Operation *op) {
        if (lazyFailed)
          return;
        if (auto reg = dyn_cast<pyc::RegOp>(op)) {
          if (failed(emitLazySlices(op, reg.getQ())))
            lazyFailed = true;
        } else if (auto delay = dyn_cast<pyc::DelayLineOp>(op)) {
          if (failed(emitLazySlices(op, delay.getQ())))
            lazyFailed = true;
        }
      });
      if (lazyFailed)
        return failure();
      bool lazyWireFailed = false;
      f.walk([&](Operation *op) {
        if (lazyWireFailed)
          return;
        if (op->getParentOfType<pyc::CombOp>())
          return;
        auto wires = op->getAttrOfType<ArrayAttr>("pyc.lazy_probe_wires");
        if (!wires)
          return;
        for (Attribute item : wires) {
          auto dict = dyn_cast<DictionaryAttr>(item);
          if (!dict) {
            op->emitError("invalid pyc.lazy_probe_wires entry");
            lazyWireFailed = true;
            return;
          }
          auto name = dict.getAs<StringAttr>("name");
          auto widthAttr = dict.getAs<IntegerAttr>("width");
          auto resultAttr = dict.getAs<IntegerAttr>("result");
          if (!name || name.getValue().empty() || !widthAttr) {
            op->emitError("lazy probe wire requires name/width");
            lazyWireFailed = true;
            return;
          }
          const std::string field = name.getValue().str();
          if (!emittedNamed.insert(field).second)
            continue;
          const unsigned width = static_cast<unsigned>(widthAttr.getInt());
          const unsigned resultIndex =
              resultAttr ? static_cast<unsigned>(resultAttr.getInt()) : 0;
          if (width == 0 || resultIndex >= op->getNumResults()) {
            op->emitError("lazy probe wire has invalid width/result: ")
                << field;
            lazyWireFailed = true;
            return;
          }
          os << "    reg.addWire<" << width << ">(reg_path("
             << cppStringLiteral(field) << "), &"
             << nt.get(op->getResult(resultIndex)) << ");\n";
        }
      });
      if (lazyWireFailed)
        return failure();
	  for (auto mem : asyncMemNMs) {
	    std::string instName = asyncMemNMInstName.lookup(mem.getOperation());
	    os << "    if (" << instName << ") reg.addMem(reg_path(\"" << instName << "\"), " << instName
	       << ", &" << instName << "->pendingWrite[0], &" << instName << "->latchedWaddr[0], &" << instName
	       << "->latchedWdata[0], &" << instName << "->latchedWstrb[0]);\n";
	  }
	  for (auto mem : syncMemNMs) {
	    std::string instName = syncMemNMInstName.lookup(mem.getOperation());
	    os << "    if (" << instName << ") reg.addMem(reg_path(\"" << instName << "\"), " << instName << ", &" << instName
	       << "->pendingWrite[0], &" << instName << "->latchedWaddr[0], &" << instName << "->latchedWdata[0], &" << instName
	       << "->latchedWstrb[0]);\n";
	  }
	  if (!instInfos.empty()) {
	    os << "    auto reg_child = [&](auto &child, const char *seg) {\n";
	    os << "      std::string p = prefix;\n";
	    os << "      p += \".\";\n";
	    os << "      p += seg;\n";
	    os << "      if (child) child->pyc_register_probes(reg, p);\n";
	    os << "    };\n";
	    for (const auto &ii : instInfos) {
	      if (!ii.ext) {
	        os << "    reg_child(" << ii.member << ", \"" << ii.seg << "\");\n";
	        continue;
	      }
	      // External black box: register its ports from the IR port names.
	      os << "    {\n";
	      os << "      std::string p = prefix + \".\" + \"" << ii.seg << "\";\n";
	      os << "      p = pyc::cpp::shortenInstancePath(p);\n";
	      auto instOp = ii.op;
	      unsigned nIn = static_cast<unsigned>(instOp.getNumOperands());
	      for (unsigned k = 0; k < nIn + instOp.getNumResults(); ++k) {
	        bool isOut = k >= nIn;
	        Type ty = isOut ? instOp.getResult(k - nIn).getType()
	                        : instOp.getOperand(k).getType();
	        const std::string &port = isOut ? ii.outPorts[k - nIn] : ii.inPorts[k];
	        os << "    reg.addWire<" << std::max(1u, bitWidth(ty)) << ">(p + \":"
	           << port << "\", &" << ii.member << "->" << port << ");\n";
	      }
	      os << "    }\n";
	    }
	  }
      auto probeAliases = probeAliasesForTop(probePlans, f.getSymName());
      if (!probeAliases.empty()) {
        for (const auto &alias : probeAliases) {
          os << "    if (const auto *src = reg.findByPath(" << cppStringLiteral(alias.sourcePath) << "))\n";
          os << "      reg.addAlias(" << cppStringLiteral(alias.canonicalPath) << ", *src);\n";
        }
      }
	  os << "  }\n\n";

	  for (auto r : regs) {
	    unsigned w = bitWidth(r.getQ().getType());
	    if (w == 0)
	      return r.emitError("invalid reg width");
    os << "  pyc::cpp::pycReg<" << w << "> *" << nt.get(r.getQ()) << "_inst = nullptr;\n";
  }
  for (int64_t loopId : regLoopIds) {
    os << "  pyc::cpp::RegLoop " << regLoopName(loopId) << ";\n";
  }
  for (int64_t dbk : delayLoopIds) {
    os << "  pyc::cpp::DelayLoop delay_loop_" << dbk << ";\n";
  }
  return success();
}

} // namespace cpp_emit
} // namespace pyc
