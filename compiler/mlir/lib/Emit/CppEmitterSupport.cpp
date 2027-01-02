#include "CppEmitterImpl.h"

using namespace mlir;

namespace pyc {
namespace cpp_emit {

// A function argument feeds only sequential clock ports when every use is a
// clock operand, an alias/wire, or an instance port that is itself clock-only.
// Those values do not change combinational outputs, so the instance eval cache
// must not treat a clock toggle as a new input.
static bool isSequentialClockUse(OpOperand &use) {
  Operation *owner = use.getOwner();
  Value value = use.get();
  if (auto reg = dyn_cast<pyc::RegOp>(owner))
    return reg.getClk() == value;
  if (auto delay = dyn_cast<pyc::DelayLineOp>(owner))
    return delay.getClk() == value;
  if (auto mem = dyn_cast<pyc::SyncMemNMOp>(owner))
    return mem.getClk() == value;
  if (auto mem = dyn_cast<pyc::AsyncMemNMOp>(owner))
    return mem.getClk() == value;
  if (auto fifo = dyn_cast<pyc::FifoOp>(owner))
    return fifo.getClk() == value;
  if (auto fifo = dyn_cast<pyc::AsyncFifoOp>(owner))
    return fifo.getInClk() == value || fifo.getOutClk() == value;
  if (auto cdc = dyn_cast<pyc::CdcSyncOp>(owner))
    return cdc.getClk() == value;
  return false;
}

bool argumentIsClockOnly(
    func::FuncOp func, unsigned argIdx, ModuleOp module,
    llvm::DenseMap<std::pair<Operation *, unsigned>, bool> &memo) {
  auto key = std::make_pair(func.getOperation(), argIdx);
  if (auto it = memo.find(key); it != memo.end())
    return it->second;
  // Assume comb-sensitive while recursing so a cycle cannot skip a real cone.
  memo[key] = false;
  if (!func || func.isDeclaration() || func.getBody().empty() ||
      argIdx >= func.getNumArguments())
    return false;

  bool clockOnly = true;
  llvm::SmallVector<Value> work{func.getArgument(argIdx)};
  llvm::DenseSet<Value> seen;
  while (!work.empty() && clockOnly) {
    Value value = work.pop_back_val();
    if (!seen.insert(value).second)
      continue;
    for (OpOperand &use : value.getUses()) {
      Operation *user = use.getOwner();
      if (auto alias = dyn_cast<pyc::AliasOp>(user)) {
        work.push_back(alias.getResult());
        continue;
      }
      if (isSequentialClockUse(use))
        continue;
      if (auto inst = dyn_cast<pyc::InstanceOp>(user)) {
        auto calleeAttr = inst->getAttrOfType<FlatSymbolRefAttr>("callee");
        func::FuncOp callee;
        if (calleeAttr)
          callee = module.lookupSymbol<func::FuncOp>(calleeAttr.getValue());
        if (!callee ||
            !argumentIsClockOnly(callee, use.getOperandNumber(), module, memo)) {
          clockOnly = false;
          break;
        }
        continue;
      }
      clockOnly = false;
      break;
    }
  }
  memo[key] = clockOnly;
  return clockOnly;
}

// RegLoop grouping keys are (id * 4096 + width) * 2 + fused. Fused loops
// keep the legacy key name (id * 4096 + width) so their member names stay
// identical to the two-phase-only emitter output; phased sub-loops add a
// _phased suffix so the two never collide.
static std::string regLoopId(int64_t loopId) {
  std::string name = std::to_string(loopId >> 1);
  if ((loopId & 1) == 0)
    name += "_phased";
  return name;
}

std::string regLoopName(int64_t loopId) {
  return "reg_loop_" + regLoopId(loopId);
}

std::string sanitizeId(llvm::StringRef s) {
  std::string out;
  out.reserve(s.size() + 1);
  auto isAlpha = [](char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); };
  auto isDigit = [](char c) { return (c >= '0' && c <= '9'); };
  auto isOk = [&](char c) { return isAlpha(c) || isDigit(c) || c == '_'; };

  for (char c : s) {
    out.push_back(isOk(c) ? c : '_');
  }
  if (out.empty() || isDigit(out.front()))
    out.insert(out.begin(), '_');
  return out;
}

std::string cppStringLiteral(llvm::StringRef s) {
  std::string out;
  out.reserve(s.size() + 2);
  out.push_back('"');
  for (char c : s) {
    switch (c) {
    case '\\':
      out += "\\\\\\\\";
      break;
    case '"':
      out += "\\\\\"";
      break;
    case '\n':
      out += "\\\\n";
      break;
    case '\r':
      out += "\\\\r";
      break;
    case '\t':
      out += "\\\\t";
      break;
    default:
      out.push_back(c);
      break;
    }
  }
  out.push_back('"');
  return out;
}

std::string cppType(Type ty) {
  if (isa<pyc::ClockType>(ty) || isa<pyc::ResetType>(ty))
    return "pyc::cpp::Wire<1>";
  if (auto intTy = dyn_cast<IntegerType>(ty))
    return "pyc::cpp::Wire<" + std::to_string(intTy.getWidth()) + ">";
  std::string msg;
  llvm::raw_string_ostream os(msg);
  os << "CppEmitter: unsupported type in cppType(): " << ty;
  llvm::report_fatal_error(llvm::StringRef(os.str()));
}

unsigned bitWidth(Type ty) {
  if (isa<pyc::ClockType>(ty) || isa<pyc::ResetType>(ty))
    return 1;
  if (auto intTy = dyn_cast<IntegerType>(ty))
    return intTy.getWidth();
  return 0;
}

unsigned planeWords(Type ty) {
  return (bitWidth(ty) + 63u) / 64u;
}

// Raw-word expression for a value's storage.
std::string firstLeafData(Type ty, const std::string &name) {
  (void)ty;
  return name + ".data()";
}

std::size_t packedWireWordCount(Type ty) {
  if (isa<pyc::ClockType, pyc::ResetType>(ty))
    return 1;
  if (auto intTy = dyn_cast<IntegerType>(ty))
    return std::max<std::size_t>(1, (intTy.getWidth() + 63u) / 64u);
  return 0;
}

// Emit ProbeRegistry registration for a wire-kind value.
void emitWireProbes(llvm::raw_ostream &os, Type ty, unsigned w,
                           const std::string &fieldPath, const std::string &cppExpr) {
  (void)ty;
  os << "    reg.addWire<" << w << ">(reg_path(" << cppStringLiteral(fieldPath) << "), &" << cppExpr << ");\n";
}

static FailureOr<uint64_t> readScheduleUnsigned(Operation *op,
                                                StringRef attrName,
                                                unsigned resultIndex) {
  auto values = op->getAttrOfType<ArrayAttr>(attrName);
  if (!values || values.size() != op->getNumResults() ||
      resultIndex >= values.size())
    return op->emitError("C++ emitter requires valid per-result schedule attribute '")
           << attrName << "'";
  auto value = dyn_cast<IntegerAttr>(values[resultIndex]);
  if (!value || value.getInt() < 0)
    return op->emitError("C++ emitter requires unsigned values in schedule attribute '")
           << attrName << "'";
  return static_cast<uint64_t>(value.getInt());
}

/// Reads the verified pyc.change_schedule.v1 contract without rebuilding any
/// dependency edges. The emitter deliberately treats these attributes as the
/// sole semantic source for change-driven fanout.
FailureOr<EmissionSchedule> readEmissionSchedule(func::FuncOp func) {
  auto summary =
      func->getAttrOfType<DictionaryAttr>(kChangeScheduleSummaryAttr);
  if (!summary)
    return func.emitError(
        "C++ emission requires pyc.change_schedule.summary");
  auto schema = summary.getAs<StringAttr>("schema");
  auto nodeCountAttr = summary.getAs<IntegerAttr>("node_count");
  auto edgeCountAttr = summary.getAs<IntegerAttr>("edge_count");
  auto rankCountAttr = summary.getAs<IntegerAttr>("rank_count");
  if (!schema || schema.getValue() != kChangeScheduleSchema ||
      !nodeCountAttr || nodeCountAttr.getInt() < 0 || !edgeCountAttr ||
      edgeCountAttr.getInt() < 0 || !rankCountAttr ||
      rankCountAttr.getInt() < 0)
    return func.emitError(
        "C++ emission requires valid pyc.change_schedule.v1 summary schema");

  const uint64_t nodeCount = static_cast<uint64_t>(nodeCountAttr.getInt());
  const uint64_t edgeCount = static_cast<uint64_t>(edgeCountAttr.getInt());
  const uint64_t rankCount = static_cast<uint64_t>(rankCountAttr.getInt());
  EmissionSchedule schedule;
  schedule.nodes.resize(nodeCount);
  llvm::SmallVector<bool> seen(nodeCount, false);
  llvm::SmallVector<bool> seenSlots(nodeCount, false);
  uint64_t actualEdgeCount = 0;
  uint64_t actualRankCount = 0;

  for (Block &block : func.getBody()) {
    for (Operation &op : block) {
      if (!isChangeScheduleNode(&op))
        continue;
      for (auto result : llvm::enumerate(op.getResults())) {
        unsigned resultIndex = static_cast<unsigned>(result.index());
        auto id = readScheduleUnsigned(&op, kChangeScheduleNodeAttr,
                                       resultIndex);
        auto rank = readScheduleUnsigned(&op, kChangeScheduleRankAttr,
                                         resultIndex);
        auto slot = readScheduleUnsigned(&op, kChangeScheduleSlotAttr,
                                         resultIndex);
        if (failed(id) || failed(rank) || failed(slot))
          return failure();
        if (*id >= nodeCount || *slot >= nodeCount || *rank >= rankCount ||
            seen[*id] || seenSlots[*slot])
          return op.emitError(
              "C++ emitter cannot map duplicate or out-of-range schedule node/rank/slot");

        auto allFanouts =
            op.getAttrOfType<ArrayAttr>(kChangeScheduleFanoutAttr);
        if (!allFanouts || allFanouts.size() != op.getNumResults())
          return op.emitError(
              "C++ emitter requires valid per-result schedule fanout arrays");
        auto fanout = dyn_cast<ArrayAttr>(allFanouts[resultIndex]);
        if (!fanout)
          return op.emitError(
              "C++ emitter requires each schedule fanout entry to be an array");

        EmissionScheduleNode node;
        node.operation = &op;
        node.resultIndex = resultIndex;
        node.id = *id;
        node.rank = *rank;
        node.slot = *slot;
        uint64_t previous = 0;
        bool hasPrevious = false;
        for (Attribute targetAttr : fanout) {
          auto target = dyn_cast<IntegerAttr>(targetAttr);
          if (!target || target.getInt() < 0 ||
              static_cast<uint64_t>(target.getInt()) >= nodeCount)
            return op.emitError(
                "C++ emitter cannot map invalid schedule fanout target");
          uint64_t targetId = static_cast<uint64_t>(target.getInt());
          if (targetId <= node.id || (hasPrevious && targetId <= previous))
            return op.emitError(
                "C++ emitter requires sorted forward schedule fanout");
          node.fanout.push_back(targetId);
          previous = targetId;
          hasPrevious = true;
        }
        actualEdgeCount += node.fanout.size();
        actualRankCount = std::max(actualRankCount, node.rank + 1);
        seen[node.id] = true;
        seenSlots[node.slot] = true;
        schedule.nodes[node.id] = std::move(node);
        schedule.valueToNode.try_emplace(result.value(),
                                         static_cast<unsigned>(*id));
      }
    }
  }

  if (llvm::any_of(seen, [](bool present) { return !present; }) ||
      llvm::any_of(seenSlots, [](bool present) { return !present; }) ||
      actualEdgeCount != edgeCount || actualRankCount != rankCount)
    return func.emitError(
        "C++ emitter schedule nodes do not match summary counts");
  return schedule;
}

static std::string portNameFromAttrs(std::optional<ArrayAttr> names, unsigned idx,
                                     llvm::StringRef fallback) {
  if (names && *names && idx < names->size())
    if (auto s = dyn_cast<StringAttr>((*names)[idx]))
      return sanitizeId(s.getValue());
  return std::string(fallback) + std::to_string(idx);
}

std::string getPortName(func::FuncOp f, unsigned idx, bool isResult) {
  return isResult
             ? portNameFromAttrs(f->getAttrOfType<ArrayAttr>("result_names"), idx, "out")
             : portNameFromAttrs(f->getAttrOfType<ArrayAttr>("arg_names"), idx, "arg");
}

std::string getPortCanonicalFieldPath(func::FuncOp f, unsigned idx, bool isResult) {
  if (!isResult) {
    if (auto names = f->getAttrOfType<ArrayAttr>("arg_names")) {
      if (idx < names.size())
        if (auto s = dyn_cast<StringAttr>(names[idx]))
          return s.getValue().str();
    }
    return "arg" + std::to_string(idx);
  }
  if (auto names = f->getAttrOfType<ArrayAttr>("result_names")) {
    if (idx < names.size())
      if (auto s = dyn_cast<StringAttr>(names[idx]))
        return s.getValue().str();
  }
  return "out" + std::to_string(idx);
}

template <typename NameAt>
static void computeUniqueNames(unsigned numInputs, unsigned numResults, NameAt nameAt,
                               std::vector<std::string> &inNames,
                               std::vector<std::string> &outNames) {
  NameTable nt;
  inNames.clear();
  outNames.clear();
  inNames.reserve(numInputs);
  outNames.reserve(numResults);
  for (unsigned i = 0; i < numInputs; ++i)
    inNames.push_back(nt.unique(nameAt(i, /*isResult=*/false)));
  for (unsigned i = 0; i < numResults; ++i)
    outNames.push_back(nt.unique(nameAt(i, /*isResult=*/true)));
}

void computeUniquePortNames(func::FuncOp f, std::vector<std::string> &inNames, std::vector<std::string> &outNames) {
  auto fTy = f.getFunctionType();
  computeUniqueNames(
      fTy.getNumInputs(), fTy.getNumResults(),
      [&](unsigned i, bool isResult) { return getPortName(f, i, isResult); },
      inNames, outNames);
}

// External-module ports carry their names in the ext symbol (the callee has no body).
void computeUniqueExtPortNames(pyc::ExtModuleOp ext,
                                      std::vector<std::string> &inNames,
                                      std::vector<std::string> &outNames) {
  auto ft = ext.getFunctionType();
  auto argNames = ext.getArgNames();
  auto resultNames = ext.getResultNames();
  computeUniqueNames(
      ft.getNumInputs(), ft.getNumResults(),
      [&](unsigned i, bool isResult) {
        return isResult ? portNameFromAttrs(resultNames, i, "out")
                        : portNameFromAttrs(argNames, i, "arg");
      },
      inNames, outNames);
}

bool functionHasSequentialState(func::FuncOp f,
                                       ModuleOp mod,
                                       llvm::DenseMap<Operation *, SeqStateKind> &memo) {
  if (!f)
    return true;

  if (auto it = memo.find(f.getOperation()); it != memo.end()) {
    if (it->second == SeqStateKind::Visiting) {
      // Cyclic/self-recursive hierarchy is treated as sequential to stay safe.
      return true;
    }
    return it->second == SeqStateKind::HasSequential;
  }

  memo[f.getOperation()] = SeqStateKind::Visiting;
  bool hasSeq = false;

  Region *callable = f.getCallableRegion();
  auto bodyBlock = (!callable || callable->empty()) ? nullptr : &callable->front();
  if (!bodyBlock) {
    memo[f.getOperation()] = SeqStateKind::HasSequential;
    return true;
  }

  for (Operation &op : *bodyBlock) {
    if (isa<pyc::RegOp,
            pyc::DelayLineOp,
            pyc::FifoOp,
            pyc::AsyncMemNMOp,
            pyc::SyncMemNMOp,
            pyc::AsyncFifoOp,
            pyc::CdcSyncOp>(op)) {
      hasSeq = true;
      break;
    }

    if (auto inst = dyn_cast<pyc::InstanceOp>(op)) {
      auto calleeAttr = inst->getAttrOfType<FlatSymbolRefAttr>("callee");
      if (!calleeAttr) {
        hasSeq = true;
        break;
      }
      auto callee = mod.lookupSymbol<func::FuncOp>(calleeAttr.getValue());
      if (!callee) {
        hasSeq = true;
        break;
      }
      if (functionHasSequentialState(callee, mod, memo)) {
        hasSeq = true;
        break;
      }
    }
  }

  memo[f.getOperation()] = hasSeq ? SeqStateKind::HasSequential : SeqStateKind::NoSequential;
  return hasSeq;
}

} // namespace cpp_emit
} // namespace pyc
