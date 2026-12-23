#include "pyc/Emit/CppEmitter.h"

#include "pyc/Dialect/PYC/PYCOps.h"
#include "pyc/Dialect/PYC/PYCTypes.h"
#include "pyc/Dialect/PYC/MemInitAttr.h"
#include "pyc/Transforms/ChangeDrivenSchedule.h"
#include "pyc/Transforms/StateOptimization.h"

#include "mlir/Dialect/Arith/IR/Arith.h"
#include "mlir/Dialect/Func/IR/FuncOps.h"
#include "mlir/IR/Attributes.h"
#include "mlir/IR/BuiltinAttributes.h"
#include "mlir/IR/BuiltinOps.h"
#include "mlir/IR/Types.h"
#include "mlir/IR/Visitors.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/SmallSet.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/StringMap.h"
#include "llvm/ADT/StringSet.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/Support/ErrorHandling.h"
#include "llvm/Support/JSON.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/raw_ostream.h"

#include <algorithm>
#include <cstdint>
#include <functional>
#include <map>
#include <tuple>
#include <limits>
#include <optional>
#include <string>
#include <thread>
#include <vector>

using namespace mlir;

namespace pyc {
namespace {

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

static bool argumentIsClockOnly(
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

// ---------------------------------------------------------------------------
// placement attribute readers (used internally by the emitter)
// ---------------------------------------------------------------------------

// Above this many sibling instances the per-instance switch body of the fork
// group costs more I-cache than the fork saves, so the serial chunked emission
// is kept instead.
static constexpr unsigned kMaxParallelInstances = 32;

static CppEmitterOptions effectiveEmitOpts(ModuleOp module, const CppEmitterOptions &opts) {
  CppEmitterOptions out = opts;
  if (auto chunk = getModuleCombChunkNodes(module)) {
    out.combChunkNodes = *chunk;
    out.evalTopoChunkNodes = *chunk;
  }
  return out;
}

static LogicalResult requireCombChunkConfig(ModuleOp module) {
  if (getModuleCombChunkNodes(module))
    return success();
  return module.emitError(
      "missing pyc.cpp.comb_chunk_nodes; run pyc-cpp-placement before C++ emit");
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

static std::string regLoopName(int64_t loopId) {
  return "reg_loop_" + regLoopId(loopId);
}


static std::string sanitizeId(llvm::StringRef s) {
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

static std::string cppStringLiteral(llvm::StringRef s) {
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

static std::string cppType(Type ty) {
  if (isa<pyc::ClockType>(ty) || isa<pyc::ResetType>(ty))
    return "pyc::cpp::Wire<1>";
  if (auto intTy = dyn_cast<IntegerType>(ty))
    return "pyc::cpp::Wire<" + std::to_string(intTy.getWidth()) + ">";
  std::string msg;
  llvm::raw_string_ostream os(msg);
  os << "CppEmitter: unsupported type in cppType(): " << ty;
  llvm::report_fatal_error(llvm::StringRef(os.str()));
}


static unsigned bitWidth(Type ty) {
  if (isa<pyc::ClockType>(ty) || isa<pyc::ResetType>(ty))
    return 1;
  if (auto intTy = dyn_cast<IntegerType>(ty))
    return intTy.getWidth();
  return 0;
}

static unsigned planeWords(Type ty) {
  return (bitWidth(ty) + 63u) / 64u;
}

// Raw-word expression for a value's storage.
static std::string firstLeafData(Type ty, const std::string &name) {
  (void)ty;
  return name + ".data()";
}

static std::size_t packedWireWordCount(Type ty) {
  if (isa<pyc::ClockType, pyc::ResetType>(ty))
    return 1;
  if (auto intTy = dyn_cast<IntegerType>(ty))
    return std::max<std::size_t>(1, (intTy.getWidth() + 63u) / 64u);
  return 0;
}

// Emit ProbeRegistry registration for a wire-kind value.
static void emitWireProbes(llvm::raw_ostream &os, Type ty, unsigned w,
                           const std::string &fieldPath, const std::string &cppExpr) {
  (void)ty;
  os << "    reg.addWire<" << w << ">(reg_path(" << cppStringLiteral(fieldPath) << "), &" << cppExpr << ");\n";
}

struct NameTable {
  llvm::DenseMap<Value, std::string> names;
  llvm::StringMap<unsigned> used;
  int next = 0;

  std::string unique(std::string base) {
    unsigned &n = used[base];
    n++;
    if (n == 1)
      return base;
    return base + "_" + std::to_string(n);
  }

  std::string get(Value v) {
    if (auto it = names.find(v); it != names.end())
      return it->second;
    if (Value target = getValueCppAliasTarget(v)) {
      std::string n = get(target);
      names.try_emplace(v, n);
      return n;
    }
    if (Operation *def = v.getDefiningOp()) {
      if (auto nAttr = def->getAttrOfType<StringAttr>("pyc.name")) {
        auto lazy = def->getAttrOfType<BoolAttr>("pyc.observe_lazy");
        if (!lazy || !lazy.getValue()) {
          std::string cand = unique(sanitizeId(nAttr.getValue()));
          names.try_emplace(v, cand);
          return cand;
        }
      }
      // Fall back to op-based names for readability (instead of v1/v2/...).
      std::string base = sanitizeId(def->getName().getStringRef());
      if (base.empty())
        base = "v";
      base += "_" + std::to_string(++next);
      std::string cand = unique(base);
      names.try_emplace(v, cand);
      return cand;
    }
    std::string n = unique("arg_" + std::to_string(++next));
    names.try_emplace(v, n);
    return n;
  }
};

struct EmissionScheduleNode {
  Operation *operation = nullptr;
  unsigned resultIndex = 0;
  uint64_t id = 0;
  uint64_t rank = 0;
  uint64_t slot = 0;
  llvm::SmallVector<uint64_t> fanout;
};

struct EmissionSchedule {
  llvm::SmallVector<EmissionScheduleNode> nodes;
  llvm::DenseMap<Value, unsigned> valueToNode;
};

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
static FailureOr<EmissionSchedule> readEmissionSchedule(func::FuncOp func) {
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

static std::string getPortName(func::FuncOp f, unsigned idx, bool isResult) {
  return isResult
             ? portNameFromAttrs(f->getAttrOfType<ArrayAttr>("result_names"), idx, "out")
             : portNameFromAttrs(f->getAttrOfType<ArrayAttr>("arg_names"), idx, "arg");
}

static std::string getPortCanonicalFieldPath(func::FuncOp f, unsigned idx, bool isResult) {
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

struct ProbeAliasEntry {
  std::string canonicalPath;
  std::string sourcePath;
};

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

static void computeUniquePortNames(func::FuncOp f, std::vector<std::string> &inNames, std::vector<std::string> &outNames) {
  auto fTy = f.getFunctionType();
  computeUniqueNames(
      fTy.getNumInputs(), fTy.getNumResults(),
      [&](unsigned i, bool isResult) { return getPortName(f, i, isResult); },
      inNames, outNames);
}

// External-module ports carry their names in the ext symbol (the callee has no body).
static void computeUniqueExtPortNames(pyc::ExtModuleOp ext,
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

enum class SeqStateKind : std::uint8_t {
  Unknown = 0,
  Visiting = 1,
  NoSequential = 2,
  HasSequential = 3,
};

static bool functionHasSequentialState(func::FuncOp f,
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

static void assignExpr(Value result, Type ty, llvm::raw_ostream &os, NameTable &nt,
                       llvm::function_ref<void(llvm::raw_ostream &)> buildExpr,
                       CppEmitterPlacementState *ps) {
  std::string expr;
  llvm::raw_string_ostream ess(expr);
  buildExpr(ess);
  if (ps)
    ps->emitValueAssign(result, ty, nt.get(result), ess.str(), os);
  else
    os << "    " << nt.get(result) << " = " << ess.str() << ";\n";
}

inline const llvm::DenseMap<int64_t, llvm::SmallVector<pyc::DelayLineOp>>
    kEmptyDelayLoops{};

// Loop-aware delay tap read. Empty delayLoopLines = per-object expression.
static std::string delayTapReadExpr(
    pyc::DelayLineOp delay, unsigned depth, NameTable &nt,
    const llvm::DenseMap<int64_t, llvm::SmallVector<pyc::DelayLineOp>> &delayLoopLines) {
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
        return "delay_loop_" + std::to_string(key) + ".lane_tap<" +
               std::to_string(dw) + ">(" +
               std::to_string(lane) + "u, " + std::to_string(depth) + "u)";
      }
    }
  }
  return inst + "->tap(" + std::to_string(depth) + "u)";
}

// Initialiser expression for an integer constant op: a Wire<N> constructed
// from its little-endian 64-bit words, e.g. pyc::cpp::Wire<8>({0x7ull}).
// Empty if op is not a supported integer constant. The same text serves as
// the default member initialiser of a top-level constant and as the
// right-hand side of a constant assignment inside a comb.
static std::string constantInitExpr(Operation &op) {
  std::string expr;
  llvm::raw_string_ostream e(expr);
  if (auto c = dyn_cast<arith::ConstantOp>(op)) {
    auto value = dyn_cast<IntegerAttr>(c.getValue());
    unsigned w = bitWidth(c.getType());
    if (!value || w == 0)
      return {};
    const llvm::APInt &bits = value.getValue();
    unsigned words = (w + 63u) / 64u;
    if (words == 1) {
      e << "pyc::cpp::Wire<" << w << ">(0x"
        << llvm::utohexstr(bits.extractBitsAsZExtValue(w, 0u)) << "ull)";
      return expr;
    }
    e << "pyc::cpp::Wire<" << w << ">({";
    for (unsigned i = 0; i < words; ++i) {
      if (i)
        e << ", ";
      e << "0x"
        << llvm::utohexstr(bits.extractBitsAsZExtValue(
               std::min(64u, w - i * 64u), i * 64u))
        << "ull";
    }
    e << "})";
    return expr;
  }
  if (auto c = dyn_cast<pyc::ConstantOp>(op)) {
    unsigned w = bitWidth(c.getType());
    if (w == 0)
      return {};
    auto v = c.getValueAttr().getValue();
    unsigned words = (w + 63u) / 64u;
    if (words == 1) {
      e << "pyc::cpp::Wire<" << w << ">(0x"
        << llvm::utohexstr(v.getRawData()[0]) << "ull)";
      return expr;
    }
    e << "pyc::cpp::Wire<" << w << ">({";
    for (unsigned i = 0; i < words; i++) {
      if (i)
        e << ", ";
      std::uint64_t word = v.getRawData()[i];
      e << "0x" << llvm::utohexstr(word) << "ull";
    }
    e << "})";
    return expr;
  }
  return {};
}

static LogicalResult emitCombAssign(Operation &op, llvm::raw_ostream &os, NameTable &nt,
                                    CppEmitterPlacementState *ps = nullptr,
                                    const llvm::DenseMap<int64_t, llvm::SmallVector<pyc::DelayLineOp>> *delayLoopLines = nullptr,
                                    llvm::StringRef structName = llvm::StringRef()) {
  if (ps) {
    for (Value v : op.getOperands())
      (void)ps->emitLocalDeclIfNeeded(v, v.getType(), nt.get(v), os);
  }
  if (auto c = dyn_cast<arith::ConstantOp>(op)) {
    std::string init = constantInitExpr(op);
    if (init.empty())
      return c.emitError(
          "C++ emitter only supports integer arith.constant values");
    assignExpr(c.getResult(), c.getType(), os, nt,
               [&](llvm::raw_ostream &e) { e << init; }, ps);
    return success();
  }
  if (auto c = dyn_cast<pyc::ConstantOp>(op)) {
    std::string init = constantInitExpr(op);
    if (init.empty())
      return c.emitError("invalid constant width");
    assignExpr(c.getResult(), c.getType(), os, nt,
               [&](llvm::raw_ostream &e) { e << init; }, ps);
    return success();
  }
  if (auto a = dyn_cast<pyc::AliasOp>(op)) {
    if (getValueCppStorage(a.getResult()) == CppStorageKind::Alias)
      return success();
    assignExpr(a.getResult(), a.getType(), os, nt,
               [&](llvm::raw_ostream &e) { e << nt.get(a.getIn()); }, ps);
    return success();
  }
  if (auto ra = dyn_cast<pyc::ResetActiveOp>(op)) {
    assignExpr(ra.getActive(), ra.getActive().getType(), os, nt,
               [&](llvm::raw_ostream &e) { e << nt.get(ra.getRst()); }, ps);
    return success();
  }
  if (auto a = dyn_cast<pyc::AddOp>(op)) {
    assignExpr(a.getResult(), a.getType(), os, nt,
               [&](llvm::raw_ostream &e) {
                 e << "(" << nt.get(a.getLhs()) << " + " << nt.get(a.getRhs()) << ")";
               },
               ps);
    return success();
  }
  if (auto s = dyn_cast<pyc::SubOp>(op)) {
    assignExpr(s.getResult(), s.getType(), os, nt,
               [&](llvm::raw_ostream &e) {
                 e << "(" << nt.get(s.getLhs()) << " - " << nt.get(s.getRhs()) << ")";
               },
               ps);
    return success();
  }
  if (auto m = dyn_cast<pyc::MulOp>(op)) {
    assignExpr(m.getResult(), m.getType(), os, nt,
               [&](llvm::raw_ostream &e) {
                 e << "(" << nt.get(m.getLhs()) << " * " << nt.get(m.getRhs()) << ")";
               },
               ps);
    return success();
  }
  if (auto d = dyn_cast<pyc::UdivOp>(op)) {
    unsigned w = bitWidth(d.getResult().getType());
    if (w == 0)
      return d.emitError("invalid udiv width");
    assignExpr(d.getResult(), d.getType(), os, nt,
               [&](llvm::raw_ostream &e) {
                 e << "pyc::cpp::udiv<" << w << ">(" << nt.get(d.getLhs()) << ", " << nt.get(d.getRhs()) << ")";
               },
               ps);
    return success();
  }
  if (auto r = dyn_cast<pyc::UremOp>(op)) {
    unsigned w = bitWidth(r.getResult().getType());
    if (w == 0)
      return r.emitError("invalid urem width");
    assignExpr(r.getResult(), r.getType(), os, nt,
               [&](llvm::raw_ostream &e) {
                 e << "pyc::cpp::urem<" << w << ">(" << nt.get(r.getLhs()) << ", " << nt.get(r.getRhs()) << ")";
               },
               ps);
    return success();
  }
  if (auto d = dyn_cast<pyc::SdivOp>(op)) {
    unsigned w = bitWidth(d.getResult().getType());
    if (w == 0)
      return d.emitError("invalid sdiv width");
    assignExpr(d.getResult(), d.getType(), os, nt,
               [&](llvm::raw_ostream &e) {
                 e << "pyc::cpp::sdiv<" << w << ">(" << nt.get(d.getLhs()) << ", " << nt.get(d.getRhs()) << ")";
               },
               ps);
    return success();
  }
  if (auto r = dyn_cast<pyc::SremOp>(op)) {
    unsigned w = bitWidth(r.getResult().getType());
    if (w == 0)
      return r.emitError("invalid srem width");
    assignExpr(r.getResult(), r.getType(), os, nt,
               [&](llvm::raw_ostream &e) {
                 e << "pyc::cpp::srem<" << w << ">(" << nt.get(r.getLhs()) << ", " << nt.get(r.getRhs()) << ")";
               },
               ps);
    return success();
  }
  if (auto m = dyn_cast<pyc::MuxOp>(op)) {
    unsigned w = bitWidth(m.getResult().getType());
    if (w == 0)
      return m.emitError("invalid mux width");
    assignExpr(m.getResult(), m.getType(), os, nt,
               [&](llvm::raw_ostream &e) {
                 e << "pyc::cpp::mux<" << w << ">(" << nt.get(m.getSel()) << ", " << nt.get(m.getA()) << ", "
                   << nt.get(m.getB()) << ")";
               },
               ps);
    return success();
  }
  if (auto p = dyn_cast<pyc::PrioSelectOp>(op)) {
    unsigned w = bitWidth(p.getResult().getType());
    assignExpr(p.getResult(), p.getType(), os, nt,
               [&](llvm::raw_ostream &e) {
                 std::string expr = nt.get(p.getDefaultValue());
                 for (unsigned i = p.getVals().size(); i-- > 0;)
                   expr = "pyc::cpp::mux<" + std::to_string(w) + ">(" +
                          nt.get(p.getConds()[i]) + ", " + nt.get(p.getVals()[i]) +
                          ", " + expr + ")";
                 e << expr;
               },
               ps);
    return success();
  }
  if (auto s = dyn_cast<pyc::IndexedSelectOp>(op)) {
    unsigned w = bitWidth(s.getResult().getType());
    const std::string defName = nt.get(s.getDefaultValue());
    std::string expr;
    bool table = !structName.empty() && bitWidth(s.getIndex().getType()) <= 64;
    for (Value arm : s.getArms())
      if (getValueCppStorage(arm) != CppStorageKind::Struct)
        table = false;
    if (table) {
      const std::string tbl = nt.unique("_pyc_rf");
      const std::string idxv = nt.unique("_pyc_rf_idx");
      const std::uint64_t lo = static_cast<std::uint64_t>(s.getLo());
      const std::uint64_t n = s.getArms().size();
      os << "    static const pyc::cpp::Wire<" << w << "> " << structName
         << "::* const " << tbl << "[" << n << "] = {";
      for (unsigned i = 0; i < n; ++i) {
        if (i)
          os << ", ";
        os << "&" << structName << "::" << nt.get(s.getArms()[i]);
      }
      os << "};\n";
      os << "    const std::uint64_t " << idxv << " = " << nt.get(s.getIndex())
         << ".value();\n";
      expr = "(" + idxv + " - " + std::to_string(lo) + "u <= " +
             std::to_string(n - 1) + "u) ? (this->*" + tbl + "[" + idxv + " - " +
             std::to_string(lo) + "u]) : " + defName;
    } else {
      const unsigned iw = bitWidth(s.getIndex().getType());
      expr = defName;
      for (unsigned i = s.getArms().size(); i-- > 0;) {
        const std::uint64_t key = static_cast<std::uint64_t>(s.getLo()) + i;
        expr = "pyc::cpp::mux<" + std::to_string(w) + ">(pyc::cpp::eq<" +
               std::to_string(iw) + ">(" + nt.get(s.getIndex()) +
               ", pyc::cpp::Wire<" + std::to_string(iw) + ">({0x" +
               llvm::utohexstr(key) + "ull})), " + nt.get(s.getArms()[i]) +
               ", " + expr + ")";
      }
    }
    assignExpr(s.getResult(), s.getType(), os, nt,
               [&](llvm::raw_ostream &e) { e << expr; }, ps);
    return success();
  }
  if (auto s = dyn_cast<arith::SelectOp>(op)) {
    if (!s.getCondition().getType().isInteger(1))
      return s.emitError("C++ emitter only supports arith.select with i1 condition");
    assignExpr(s.getResult(), s.getType(), os, nt,
               [&](llvm::raw_ostream &e) {
                 e << "(" << nt.get(s.getCondition()) << ".toBool() ? " << nt.get(s.getTrueValue()) << " : "
                   << nt.get(s.getFalseValue()) << ")";
               },
               ps);
    return success();
  }
  if (auto a = dyn_cast<pyc::AndOp>(op)) {
    assignExpr(a.getResult(), a.getType(), os, nt,
               [&](llvm::raw_ostream &e) {
                 e << "(" << nt.get(a.getLhs()) << " & " << nt.get(a.getRhs()) << ")";
               },
               ps);
    return success();
  }
  if (auto o = dyn_cast<pyc::OrOp>(op)) {
    assignExpr(o.getResult(), o.getType(), os, nt,
               [&](llvm::raw_ostream &e) {
                 e << "(" << nt.get(o.getLhs()) << " | " << nt.get(o.getRhs()) << ")";
               },
               ps);
    return success();
  }
  if (auto x = dyn_cast<pyc::XorOp>(op)) {
    assignExpr(x.getResult(), x.getType(), os, nt,
               [&](llvm::raw_ostream &e) {
                 e << "(" << nt.get(x.getLhs()) << " ^ " << nt.get(x.getRhs()) << ")";
               },
               ps);
    return success();
  }
  if (auto n = dyn_cast<pyc::NotOp>(op)) {
    assignExpr(n.getResult(), n.getType(), os, nt,
               [&](llvm::raw_ostream &e) { e << "(~" << nt.get(n.getIn()) << ")"; }, ps);
    return success();
  }
  if (auto e = dyn_cast<pyc::EqOp>(op)) {
    unsigned w = bitWidth(e.getLhs().getType());
    if (w == 0)
      return e.emitError("invalid eq width");
    assignExpr(e.getResult(), e.getType(), os, nt,
               [&](llvm::raw_ostream &eout) {
                 eout << "pyc::cpp::eq<" << w << ">(" << nt.get(e.getLhs()) << ", " << nt.get(e.getRhs()) << ")";
               },
               ps);
    return success();
  }
  if (auto u = dyn_cast<pyc::UltOp>(op)) {
    unsigned w = bitWidth(u.getLhs().getType());
    if (w == 0)
      return u.emitError("invalid ult width");
    assignExpr(u.getResult(), u.getType(), os, nt,
               [&](llvm::raw_ostream &eout) {
                 eout << "pyc::cpp::ult<" << w << ">(" << nt.get(u.getLhs()) << ", " << nt.get(u.getRhs()) << ")";
               },
               ps);
    return success();
  }
  if (auto s = dyn_cast<pyc::SltOp>(op)) {
    unsigned w = bitWidth(s.getLhs().getType());
    if (w == 0)
      return s.emitError("invalid slt width");
    assignExpr(s.getResult(), s.getType(), os, nt,
               [&](llvm::raw_ostream &e) {
                 e << "pyc::cpp::Wire<1>((pyc::cpp::slt<" << w << ">(" << nt.get(s.getLhs()) << ", "
                   << nt.get(s.getRhs()) << ")) ? 1u : 0u)";
               },
               ps);
    return success();
  }
  if (auto t = dyn_cast<pyc::TruncOp>(op)) {
    unsigned iw = bitWidth(t.getIn().getType());
    unsigned ow = bitWidth(t.getResult().getType());
    if (iw == 0 || ow == 0)
      return t.emitError("invalid trunc width");
    assignExpr(t.getResult(), t.getType(), os, nt,
               [&](llvm::raw_ostream &e) {
                 e << "pyc::cpp::trunc<" << ow << ", " << iw << ">(" << nt.get(t.getIn()) << ")";
               },
               ps);
    return success();
  }
  if (auto z = dyn_cast<pyc::ZextOp>(op)) {
    unsigned iw = bitWidth(z.getIn().getType());
    unsigned ow = bitWidth(z.getResult().getType());
    if (iw == 0 || ow == 0)
      return z.emitError("invalid zext width");
    assignExpr(z.getResult(), z.getType(), os, nt,
               [&](llvm::raw_ostream &e) {
                 e << "pyc::cpp::zext<" << ow << ", " << iw << ">(" << nt.get(z.getIn()) << ")";
               },
               ps);
    return success();
  }
  if (auto s = dyn_cast<pyc::SextOp>(op)) {
    unsigned iw = bitWidth(s.getIn().getType());
    unsigned ow = bitWidth(s.getResult().getType());
    if (iw == 0 || ow == 0)
      return s.emitError("invalid sext width");
    assignExpr(s.getResult(), s.getType(), os, nt,
               [&](llvm::raw_ostream &e) {
                 e << "pyc::cpp::sext<" << ow << ", " << iw << ">(" << nt.get(s.getIn()) << ")";
               },
               ps);
    return success();
  }
  if (auto ex = dyn_cast<pyc::ExtractOp>(op)) {
    unsigned iw = bitWidth(ex.getIn().getType());
    unsigned ow = bitWidth(ex.getResult().getType());
    if (iw == 0 || ow == 0)
      return ex.emitError("invalid extract width");
    assignExpr(ex.getResult(), ex.getType(), os, nt,
               [&](llvm::raw_ostream &e) {
                 e << "pyc::cpp::extract<" << ow << ", " << iw << ">(" << nt.get(ex.getIn()) << ", "
                   << ex.getLsbAttr().getInt() << "u)";
               },
               ps);
    return success();
  }
  if (auto tap = dyn_cast<pyc::DelayTapOp>(op)) {
    auto delay = tap.getLine().getDefiningOp<pyc::DelayLineOp>();
    auto depth = tap.getDepth();
    if (!delay || !depth)
      return tap.emitError("invalid delay tap source or depth");
    assignExpr(tap.getTap(), tap.getTap().getType(), os, nt,
               [&](llvm::raw_ostream &e) {
                 e << delayTapReadExpr(delay,
                                       static_cast<unsigned>(*depth),
                                       nt,
                                       delayLoopLines ? *delayLoopLines
                                                   : kEmptyDelayLoops);
               },
               ps);
    return success();
  }
  if (auto sh = dyn_cast<pyc::ShliOp>(op)) {
    unsigned w = bitWidth(sh.getResult().getType());
    if (w == 0)
      return sh.emitError("invalid shli width");
    assignExpr(sh.getResult(), sh.getType(), os, nt,
               [&](llvm::raw_ostream &e) {
                 e << "pyc::cpp::shl<" << w << ">(" << nt.get(sh.getIn()) << ", " << sh.getAmountAttr().getInt()
                   << "u)";
               },
               ps);
    return success();
  }
  if (auto sh = dyn_cast<pyc::LshriOp>(op)) {
    unsigned w = bitWidth(sh.getResult().getType());
    if (w == 0)
      return sh.emitError("invalid lshri width");
    assignExpr(sh.getResult(), sh.getType(), os, nt,
               [&](llvm::raw_ostream &e) {
                 e << "pyc::cpp::lshr<" << w << ">(" << nt.get(sh.getIn()) << ", " << sh.getAmountAttr().getInt()
                   << "u)";
               },
               ps);
    return success();
  }
  if (auto sh = dyn_cast<pyc::AshriOp>(op)) {
    unsigned w = bitWidth(sh.getResult().getType());
    if (w == 0)
      return sh.emitError("invalid ashri width");
    assignExpr(sh.getResult(), sh.getType(), os, nt,
               [&](llvm::raw_ostream &e) {
                 e << "pyc::cpp::ashr<" << w << ">(" << nt.get(sh.getIn()) << ", " << sh.getAmountAttr().getInt()
                   << "u)";
               },
               ps);
    return success();
  }
  if (auto sh = dyn_cast<pyc::ShlOp>(op)) {
    unsigned w = bitWidth(sh.getResult().getType());
    if (w == 0)
      return sh.emitError("invalid shl width");
    assignExpr(sh.getResult(), sh.getType(), os, nt,
               [&](llvm::raw_ostream &e) {
                 e << "pyc::cpp::shl<" << w << ">(" << nt.get(sh.getIn()) << ", static_cast<unsigned>("
                   << nt.get(sh.getAmount()) << ".value()))";
               },
               ps);
    return success();
  }
  if (auto sh = dyn_cast<pyc::LshrOp>(op)) {
    unsigned w = bitWidth(sh.getResult().getType());
    if (w == 0)
      return sh.emitError("invalid lshr width");
    assignExpr(sh.getResult(), sh.getType(), os, nt,
               [&](llvm::raw_ostream &e) {
                 e << "pyc::cpp::lshr<" << w << ">(" << nt.get(sh.getIn()) << ", static_cast<unsigned>("
                   << nt.get(sh.getAmount()) << ".value()))";
               },
               ps);
    return success();
  }
  if (auto sh = dyn_cast<pyc::AshrOp>(op)) {
    unsigned w = bitWidth(sh.getResult().getType());
    if (w == 0)
      return sh.emitError("invalid ashr width");
    assignExpr(sh.getResult(), sh.getType(), os, nt,
               [&](llvm::raw_ostream &e) {
                 e << "pyc::cpp::ashr<" << w << ">(" << nt.get(sh.getIn()) << ", static_cast<unsigned>("
                   << nt.get(sh.getAmount()) << ".value()))";
               },
               ps);
    return success();
  }
  if (auto c = dyn_cast<pyc::ConcatOp>(op)) {
    unsigned w = bitWidth(c.getResult().getType());
    if (w == 0)
      return c.emitError("invalid concat width");
    assignExpr(c.getResult(), c.getType(), os, nt,
               [&](llvm::raw_ostream &e) {
                 e << "pyc::cpp::concat(";
                 for (auto [i, v] : llvm::enumerate(c.getInputs())) {
                   if (i)
                     e << ", ";
                   e << nt.get(v);
                 }
                 e << ")";
               },
               ps);
    return success();
  }
  return op.emitError("unsupported combinational op for C++ emission");
}

// Fanout wake of `value` as sorted (comb dirty word, OR mask) pairs, merged
// per word: up to 64 combs sharing a dirty word collapse to one store.
// Appends to `out` without merging across prior entries.
static void collectFanoutWordMasks(
    Value value, const EmissionSchedule &schedule,
    const llvm::DenseMap<Operation *, unsigned> &combIndices,
    llvm::SmallVectorImpl<std::pair<unsigned, uint64_t>> &out) {
  auto sourceIt = schedule.valueToNode.find(value);
  if (sourceIt == schedule.valueToNode.end())
    return;

  llvm::SmallSet<unsigned, 8> uniqueFanouts;
  for (uint64_t targetId : schedule.nodes[sourceIt->second].fanout) {
    const EmissionScheduleNode &target = schedule.nodes[targetId];
    if (!isa<pyc::CombOp>(target.operation))
      continue;
    auto it = combIndices.find(target.operation);
    if (it != combIndices.end())
      uniqueFanouts.insert(it->second);
  }
  llvm::SmallVector<unsigned> fanouts(uniqueFanouts.begin(),
                                      uniqueFanouts.end());
  llvm::sort(fanouts);
  const std::size_t start = out.size();
  for (unsigned fanout : fanouts) {
    unsigned word = fanout / 64;
    uint64_t mask = uint64_t{1} << (fanout % 64);
    if (out.size() > start && out.back().first == word)
      out.back().second |= mask;
    else
      out.emplace_back(word, mask);
  }
}

static void emitMetadataCombFanout(
    Value value, llvm::raw_ostream &os, const EmissionSchedule &schedule,
    const llvm::DenseMap<Operation *, unsigned> &combIndices, NameTable &nt,
    llvm::StringRef indent = "      ", bool deferredWake = false,
    llvm::StringRef guard = {}) {
  llvm::SmallVector<std::pair<unsigned, uint64_t>> wordMasks;
  collectFanoutWordMasks(value, schedule, combIndices, wordMasks);
  if (wordMasks.empty())
    return;
  const std::string guarded = guard.empty() ? "" : " & " + guard.str();
  if (wordMasks.size() == 1) {
    // Single fanout word: mark it directly instead of a loop over a table.
    const auto &wm = wordMasks.front();
    if (deferredWake)
      os << indent << "_pyc_wake[" << wm.first << "u] |= 0x"
         << llvm::utohexstr(wm.second) << "ull" << guarded << ";\n";
    else
      os << indent << "_pyc_comb_dirty.markWordUnchecked(" << wm.first
         << "u, 0x" << llvm::utohexstr(wm.second) << "ull" << guarded << ");\n";
    return;
  }
  std::string fanoutName = "_pyc_direct_fanout_" + sanitizeId(nt.get(value));
  os << indent << "static constexpr std::array<std::pair<unsigned, std::uint64_t>, "
     << wordMasks.size() << "> " << fanoutName << "{{";
  llvm::interleaveComma(wordMasks, os, [&](const auto &wm) {
    os << "{" << wm.first << "u, 0x" << llvm::utohexstr(wm.second) << "ull}";
  });
  os << "}};\n";
  os << indent << "for (const auto &[_pyc_w, _pyc_m] : " << fanoutName << ")\n";
  if (deferredWake)
    os << indent << "  _pyc_wake[_pyc_w] |= _pyc_m" << guarded << ";\n";
  else
    os << indent << "  _pyc_comb_dirty.markWordUnchecked(_pyc_w, _pyc_m" << guarded
       << ");\n";
}

static bool hasMetadataCombFanout(
    Value value, const EmissionSchedule &schedule,
    const llvm::DenseMap<Operation *, unsigned> &combIndices) {
  llvm::SmallVector<std::pair<unsigned, uint64_t>> wordMasks;
  collectFanoutWordMasks(value, schedule, combIndices, wordMasks);
  return !wordMasks.empty();
}

static void emitGuardedMetadataCombFanout(
    llvm::StringRef condition, Value value, llvm::raw_ostream &os,
    const EmissionSchedule &schedule,
    const llvm::DenseMap<Operation *, unsigned> &combIndices, NameTable &nt,
    llvm::StringRef indent, bool deferredWake = false,
    llvm::StringRef guard = {}) {
  llvm::SmallVector<std::pair<unsigned, uint64_t>> wordMasks;
  collectFanoutWordMasks(value, schedule, combIndices, wordMasks);
  if (wordMasks.empty())
    return;
  const std::string guarded = guard.empty() ? "" : " & " + guard.str();
  if (wordMasks.size() == 1) {
    const auto &wm = wordMasks.front();
    os << indent << "if (" << condition << ") ";
    if (deferredWake)
      os << "_pyc_wake[" << wm.first << "u] |= 0x"
         << llvm::utohexstr(wm.second) << "ull" << guarded << ";\n";
    else
      os << "_pyc_comb_dirty.markWordUnchecked(" << wm.first << "u, 0x"
         << llvm::utohexstr(wm.second) << "ull" << guarded << ");\n";
    return;
  }
  os << indent << "if (" << condition << ") {\n";
  const std::string nestedIndent = indent.str() + "  ";
  emitMetadataCombFanout(value, os, schedule, combIndices, nt,
                         nestedIndent, deferredWake, guard);
  os << indent << "}\n";
}

static bool isDirtyDrivenInput(Value input) {
  // A forwarding wire/alias keeps its driver's schedule fanout, so the
  // driver's dirty mark already wakes this consumer.
  while (Value target = getValueCppAliasTarget(input))
    input = target;
  Operation *producer = input.getDefiningOp();
  return producer && isChangeScheduleNode(producer);
}

// Dispatch one run of guarded combs that share a dirty word (member indices
// increasing along the emitted order): skip a clean word with one probe,
// otherwise take the run's lowest set member bit until none is left. Bits at
// or below the dispatched one are dropped for this visit, so each member runs
// at most once per pass, exactly like one test per comb.
// The dispatcher takes the member's dirty bit before calling it.
static void emitCombRunDispatch(llvm::ArrayRef<unsigned> combIndices,
                                llvm::StringRef indent,
                                llvm::raw_ostream &os) {
  const unsigned word = combIndices.front() / 64;
  std::uint64_t mask = 0;
  for (unsigned index : combIndices)
    mask |= std::uint64_t{1} << (index % 64);
  const std::string bits = "(_pyc_comb_dirty.word(" + std::to_string(word) +
                           "u) & 0x" + llvm::utohexstr(mask) + "ull) & _pyc_rest";
  os << indent << "if (!_pyc_comb_dirty.wordClean(" << word << "u)) {\n";
  os << indent << "  std::uint64_t _pyc_rest = ~0ull;\n";
  os << indent << "  for (std::uint64_t _pyc_bits = " << bits
     << "; _pyc_bits != 0;\n";
  os << indent << "       _pyc_bits = " << bits << ") {\n";
  os << indent
     << "    _pyc_rest = ~((std::uint64_t{2} << __builtin_ctzll(_pyc_bits)) - 1);\n";
  os << indent << "    switch (__builtin_ctzll(_pyc_bits)) {\n";
  for (unsigned index : combIndices)
    os << indent << "    case " << index % 64 << ": _pyc_comb_dirty.take(" << index
       << "u); eval_comb_" << index << "(); break;\n";
  os << indent << "    }\n";
  os << indent << "  }\n";
  os << indent << "}\n";
}

// The single pyc.assign driver of a pyc.wire, or nullptr when the wire has no
// driver or more than one (the scheduler cannot order a multiply-driven wire
// either, so such an input stays polled).
static Operation *getWireDriver(Value wire) {
  Operation *driver = nullptr;
  for (OpOperand &use : wire.getUses()) {
    auto assign = dyn_cast<pyc::AssignOp>(use.getOwner());
    if (!assign || use.getOperandNumber() != 0)
      continue;
    if (driver)
      return nullptr;
    driver = assign.getSrc().getDefiningOp();
  }
  return driver;
}

// A comb input whose changes always reach the reader as a dirty mark, so the
// reader never has to compare the input itself.
//
// Results of change-schedule nodes qualify directly.  A pyc.wire qualifies
// through its single driver: the dependency graph carries the WireDriver
// edge, so the driver's result publish marks every comb that reads the wire,
// and the pyc.assign that copies the new value into the wire is a plain
// top-level statement of the same pass.  Without this a partition that reads
// a wire left over from fusion (its driver sits after the reader, so SSA
// dominance keeps it from being eliminated) is polled on every scheduler
// iteration, which turns the whole merged cone into unconditionally executed
// code however rarely the wire changes.
//
// Only one level is followed on purpose.  A wire driven by another wire, by
// a port, or by anything that is not a change-schedule node stays polled:
// this predicate may only ever drop a poll when a dirty mark is guaranteed
// to replace it.
static bool isDirtyDrivenCombInput(Value input) {
  if (isDirtyDrivenInput(input))
    return true;
  Operation *def = input.getDefiningOp();
  if (!def || !isa<pyc::WireOp>(def))
    return false;
  Operation *driver = getWireDriver(input);
  return driver && isChangeScheduleNode(driver);
}

static bool hasDirtyPolledBoundaryInput(pyc::CombOp comb) {
  return llvm::any_of(comb.getInputs(), [](Value input) {
    return !isDirtyDrivenCombInput(input);
  });
}

// Branchless polls may only assign a plain emitted name (a Wire member or a
// local); dereferences, calls and other side-effecting lvalues stay guarded.
static bool isPlainEmittedName(llvm::StringRef name) {
  return !name.empty() &&
         (llvm::isAlpha(name.front()) || name.front() == '_') &&
         llvm::all_of(name, [](char c) {
           return llvm::isAlnum(c) || c == '_';
         });
}

// True when a comb's body is the identity map: every yielded value is one of
// the block arguments. Such a comb has no logic to skip, and each of its
// result publishes already compares a result against the very port an input
// guard would compare, so a guard could only repeat work. Port relay latches
// built by the fuse-comb pass fall in this class.
static bool isIdentityComb(pyc::CombOp comb) {
  if (comb.getBody().empty())
    return false;
  Block &b = comb.getBody().front();
  if (b.getNumArguments() != comb.getNumOperands())
    return false;
  auto y = dyn_cast_or_null<pyc::YieldOp>(b.getTerminator());
  if (!y || y.getNumOperands() != comb.getNumResults())
    return false;
  for (Value v : y.getOperands()) {
    auto arg = dyn_cast<BlockArgument>(v);
    if (!arg || arg.getOwner() != &b)
      return false;
  }
  return true;
}

// Indices of a comb's external inputs that need a change snapshot. Shared by
// the snapshot declarations and the guard so the two never disagree. An
// identity comb needs no snapshots: it has no guard to consume them.
static llvm::SmallVector<unsigned> polledCombInputs(pyc::CombOp comb) {
  llvm::SmallVector<unsigned> polled;
  if (isIdentityComb(comb))
    return polled;
  for (auto [inputIndex, input] : llvm::enumerate(comb.getInputs()))
    if (!isDirtyDrivenCombInput(input))
      polled.push_back(inputIndex);
  return polled;
}

// Emit a call to eval_comb_<idx> guarded by the dirty bit and its boundary
// input snapshots, so an unchanged comb never enters the body.
static void emitGuardedCombCall(pyc::CombOp comb, unsigned idx,
                                llvm::StringRef indent, llvm::raw_ostream &os,
                                NameTable &nt, bool combStats) {
  if (isIdentityComb(comb)) {
    // Identity comb: the publishes are the change detector, so an input
    // guard would only repeat their compares. Still consume the dirty bit.
    os << indent << "(void)_pyc_comb_dirty.take(" << idx << "u);\n";
    if (combStats)
      os << indent << "(void)++_pyc_comb_stat_evals[" << idx << "];\n";
    os << indent << "eval_comb_" << idx << "();\n";
    return;
  }
  llvm::SmallVector<std::pair<unsigned, Value>> boundary;
  bool allPlain = true;
  for (unsigned inputIndex : polledCombInputs(comb)) {
    Value input = comb.getInputs()[inputIndex];
    boundary.emplace_back(inputIndex, input);
    allPlain &= isPlainEmittedName(nt.get(input));
  }
  // One OR-reduction condition speculatively checks the dirty bit and every
  // boundary snapshot; only a change updates snapshots and enters the body.
  if (allPlain) {
    const unsigned word = idx / 64;
    const std::uint64_t bit = std::uint64_t{1} << (idx % 64);
    os << indent << "{\n";
    os << indent << "  const std::uint64_t _pyc_comb_guard = (_pyc_comb_dirty.word("
       << word << "u) & 0x" << llvm::utohexstr(bit) << "ull)";
    for (auto [inputIndex, input] : boundary)
      os << " | (_pyc_comb_" << idx << "_input_" << inputIndex << " != "
         << nt.get(input) << ")";
    os << ";\n";
    os << indent << "  if (_pyc_comb_guard != 0) {\n";
    os << indent << "    _pyc_comb_dirty.take(" << idx << "u);\n";
    for (auto [inputIndex, input] : boundary)
      os << indent << "    _pyc_comb_" << idx << "_input_" << inputIndex << " = "
         << nt.get(input) << ";\n";
    os << indent << "    eval_comb_" << idx << "();\n";
    os << indent << "  }\n";
    if (combStats) {
      // Diagnostic builds only (--comb-stats): a call that changed
      // nothing is a wasted wake.
      os << indent << "  _pyc_comb_stat_evals[" << idx
         << "] += _pyc_comb_guard != 0;\n";
      os << indent << "  _pyc_comb_stat_wake_only[" << idx
         << "] += _pyc_comb_guard == 0;\n";
    }
    os << indent << "}\n";
    return;
  }
  os << indent << "{\n";
  os << indent << "  bool _pyc_comb_inputs_changed = _pyc_comb_dirty.take(" << idx
     << "u);\n";
  for (auto [inputIndex, input] : boundary) {
    std::string cacheName = "_pyc_comb_" + std::to_string(idx) + "_input_" +
                            std::to_string(inputIndex);
    if (isPlainEmittedName(nt.get(input))) {
      os << indent << "  _pyc_comb_inputs_changed |= (" << cacheName << " != "
         << nt.get(input) << ");\n";
      os << indent << "  " << cacheName << " = " << nt.get(input) << ";\n";
      continue;
    }
    os << indent << "  if (" << cacheName << " != " << nt.get(input) << ") {\n";
    os << indent << "    " << cacheName << " = " << nt.get(input) << ";\n";
    os << indent << "    _pyc_comb_inputs_changed = true;\n";
    os << indent << "  }\n";
  }
  os << indent << "  if (_pyc_comb_inputs_changed) {\n";
  if (combStats)
    os << indent << "    ++_pyc_comb_stat_evals[" << idx << "];\n";
  os << indent << "    eval_comb_" << idx << "();\n";
  os << indent << "  }";
  if (combStats)
    os << " else\n"
       << indent << "    ++_pyc_comb_stat_wake_only[" << idx << "];";
  os << "\n";
  os << indent << "}\n";
}

// Lane marks: per fused loop, the lanes whose next-state value is one result
// of a comb. The mark is emitted inside that result's publish, so a lane is
// marked only when its own next value changed this cycle. A lane whose next
// value has no comb producer (constant, delay tap, instance output, memory
// read) is permanently marked instead. Each loop owns its own mark array:
// lanes are grouped by (clock, rst, en), so a lane index does not denote the
// same register in two loops.
struct LaneMark {
  std::string array;
  unsigned word;
  std::uint64_t mask;
};

using LaneMarkTable =
    llvm::DenseMap<std::pair<unsigned, unsigned>, llvm::SmallVector<LaneMark>>;

static void emitLaneMarks(const llvm::SmallVector<LaneMark> &marks,
                          llvm::raw_ostream &os, llvm::StringRef indent,
                          llvm::StringRef guard = {}) {
  const std::string guarded = guard.empty() ? "" : " & " + guard.str();
  for (const LaneMark &m : marks)
    os << indent << m.array << "[" << m.word << "u] |= 0x"
        << llvm::utohexstr(m.mask) << "ull" << guarded << ";\n";
}

static void emitCombResultPublish(
    pyc::CombOp comb, unsigned resultIndex, Value candidate,
    llvm::raw_ostream &os, NameTable &nt, const EmissionSchedule &schedule,
    const llvm::DenseMap<Operation *, unsigned> &combIndices,
    const llvm::SmallVector<LaneMark> *laneMarks = nullptr,
    unsigned branchThreshold = 0) {
  Value result = comb.getResult(resultIndex);
  std::string resultName = nt.get(result);
  const std::string &candName = nt.get(candidate);
  llvm::SmallVector<std::pair<unsigned, std::uint64_t>> fanout;
  collectFanoutWordMasks(result, schedule, combIndices, fanout);
  const unsigned markCount =
      static_cast<unsigned>(fanout.size()) +
      (laneMarks ? static_cast<unsigned>(laneMarks->size()) : 0);
  if (markCount == 0) {
    os << "    " << resultName << " = " << candName << ";\n";
    return;
  }
  if (markCount == 1) {
    // One mark: the comparison selects the mask itself, so there is no change
    // mask for the scheduler to defer and spill behind other publishes.
    os << "    ";
    if (!fanout.empty())
      os << "_pyc_comb_dirty.markWordUnchecked(" << fanout.front().first
         << "u, (";
    else
      os << laneMarks->front().array << "[" << laneMarks->front().word
         << "u] |= ((";
    os << resultName << " != " << candName << ") ? 0x"
       << llvm::utohexstr(fanout.empty() ? laneMarks->front().mask
                           : fanout.front().second)
       << "ull : 0ull);\n";
    os << "    " << resultName << " = " << candName << ";\n";
    return;
  }
  if (branchThreshold != 0 && markCount >= branchThreshold) {
    // Branch publish: skip every mark update when the result is unchanged.
    os << "    if (PYC_UNLIKELY(" << resultName << " != " << candName << ")) {\n";
    os << "      " << resultName << " = " << candName << ";\n";
    emitMetadataCombFanout(result, os, schedule, combIndices, nt, "      ", false);
    if (laneMarks)
      emitLaneMarks(*laneMarks, os, "      ");
    os << "    }\n";
    return;
  }
  // Branchless publish: the change mask gates every mark instead of a branch.
  os << "    {\n";
  os << "      const std::uint64_t _pyc_ch = 0 - static_cast<std::uint64_t>("
     << resultName << " != " << candName << ");\n";
  os << "      " << resultName << " = " << candName << ";\n";
  emitMetadataCombFanout(result, os, schedule, combIndices, nt, "      ", false,
                          "_pyc_ch");
  if (laneMarks)
    emitLaneMarks(*laneMarks, os, "      ", "_pyc_ch");
  os << "    }\n";
}

// Emit the ops inside `block` that `root` depends on and that are not
// emitted yet, producers first, so a value is defined right before first use.
static LogicalResult emitCombCone(
    Value root, Block &block, llvm::DenseSet<Operation *> &emitted,
    llvm::raw_ostream &os, NameTable &nt, CppEmitterPlacementState &placement,
    const llvm::DenseMap<int64_t, llvm::SmallVector<pyc::DelayLineOp>>
        *delayLoopLines,
    llvm::StringRef structName) {
  llvm::SmallVector<std::pair<Operation *, bool>> work;
  auto visit = [&](Value v) {
    Operation *def = v.getDefiningOp();
    if (def && def->getBlock() == &block && !emitted.count(def))
      work.emplace_back(def, false);
  };
  visit(root);
  while (!work.empty()) {
    auto [op, ready] = work.pop_back_val();
    if (emitted.count(op))
      continue;
    if (!ready) {
      work.emplace_back(op, true);
      for (Value in : llvm::reverse(op->getOperands()))
        visit(in);
      continue;
    }
    emitted.insert(op);
    if (failed(emitCombAssign(*op, os, nt, &placement, delayLoopLines,
                              structName)))
      return failure();
  }
  return success();
}

// Collect the ops inside `block` that `root` depends on.
static void collectCombCone(Value root, Block &block,
                            llvm::DenseSet<Operation *> &cone) {
  llvm::SmallVector<Value> work{root};
  while (!work.empty()) {
    Operation *def = work.pop_back_val().getDefiningOp();
    if (!def || def->getBlock() != &block || !cone.insert(def).second)
      continue;
    for (Value in : def->getOperands())
      work.push_back(in);
  }
}

static unsigned coneOverlap(const llvm::DenseSet<Operation *> &a,
                            const llvm::DenseSet<Operation *> &b) {
  const llvm::DenseSet<Operation *> *small = &a, *big = &b;
  if (small->size() > big->size())
    std::swap(small, big);
  unsigned n = 0;
  for (Operation *op : *small)
    n += big->count(op);
  return n;
}

static LogicalResult emitCombMethod(pyc::CombOp comb,
                                    llvm::raw_ostream &os,
                                    NameTable &nt,
                                    unsigned idx,
                                    const CppEmitterOptions &opts,
                                    const EmissionSchedule &schedule,
                                    const llvm::DenseMap<Operation *, unsigned>
                                        &combIndices,
                                    const llvm::DenseMap<int64_t, llvm::SmallVector<pyc::DelayLineOp>>
                                        *delayLoopLines = nullptr,
                                    const LaneMarkTable *laneMarks = nullptr,
                                    llvm::StringRef structName = llvm::StringRef()) {
  if (comb.getBody().empty())
    return comb.emitError("pyc.comb must have a non-empty region");

  Block &b = comb.getBody().front();
  if (b.getNumArguments() != comb.getNumOperands())
    return comb.emitError("pyc.comb body block argument count must match inputs");

  // Map region args to the corresponding input values (by name).
  for (auto [i, arg] : llvm::enumerate(b.getArguments()))
    nt.names.try_emplace(arg, nt.get(comb.getInputs()[i]));

  llvm::SmallVector<Operation *> combOps;
  combOps.reserve(b.getOperations().size());
  for (Operation &op : b) {
    if (isa<pyc::YieldOp>(op))
      break;
    combOps.push_back(&op);
  }

  CppEmitterPlacementState placement;
  if (opts.combChunkNodes > 0 && combOps.size() > opts.combChunkNodes) {
    // Placement is always-on: part ownership comes from pyc.cpp.method attrs.
    std::vector<std::pair<std::string, llvm::SmallVector<Operation *>>> parts;
    for (Operation *op : combOps) {
      auto method = op->getAttrOfType<StringAttr>(kCppMethodAttr);
      if (!method)
        return op->emitError("missing pyc.cpp.method; run pyc-cpp-placement before C++ emit");
      if (parts.empty() || parts.back().first != method.getValue())
        parts.emplace_back(method.getValue().str(), llvm::SmallVector<Operation *>());
      parts.back().second.push_back(op);
    }

    std::vector<std::string> partMethods;
    partMethods.reserve(parts.size());
    for (auto &part : parts) {
      const std::string &partName = part.first;
      partMethods.push_back(partName);
      os << "  inline void " << partName << "() {\n";
      placement.beginMethod(partName);
      for (Operation *op : part.second) {
        if (failed(emitCombAssign(*op, os, nt, &placement, delayLoopLines, structName)))
          return failure();
      }
      os << "  }\n\n";
    }

    os << "  inline void eval_comb_" << idx << "() {\n";
    for (const std::string &partName : partMethods)
      os << "    " << partName << "();\n";

    auto y = dyn_cast_or_null<pyc::YieldOp>(b.getTerminator());
    if (!y)
      return comb.emitError("pyc.comb must terminate with pyc.yield");
    if (y.getNumOperands() != comb.getNumResults())
      return comb.emitError("pyc.yield operand count must match pyc.comb results");

    for (auto [i, v] : llvm::enumerate(y.getOperands())) {
      const llvm::SmallVector<LaneMark> *resultMarks = nullptr;
      if (laneMarks) {
        auto it = laneMarks->find({idx, static_cast<unsigned>(i)});
        if (it != laneMarks->end())
          resultMarks = &it->second;
      }
      emitCombResultPublish(comb, static_cast<unsigned>(i), v, os, nt,
                             schedule, combIndices, resultMarks,
                             opts.publishBranchThreshold);
    }
    os << "  }\n\n";
    return success();
  }

  std::string methodName = "eval_comb_" + std::to_string(idx);
  os << "  inline void " << methodName << "() {\n";
  placement.beginMethod(methodName);

  auto y = dyn_cast_or_null<pyc::YieldOp>(b.getTerminator());
  if (!y)
    return comb.emitError("pyc.comb must terminate with pyc.yield");
  if (y.getNumOperands() != comb.getNumResults())
    return comb.emitError("pyc.yield operand count must match pyc.comb results");

  // Each result is published right after its cone; live ranges stay short.
  for (Operation *op : combOps)
    for (Value r : op->getResults())
      nt.get(r);
  // Visit the results so that ones sharing cone ops follow each other.
  const unsigned numResults = y.getNumOperands();
  llvm::SmallVector<unsigned> resultOrder(numResults);
  for (unsigned i = 0; i < numResults; ++i)
    resultOrder[i] = i;
  if (numResults > 1 && numResults <= 1024) {
    llvm::SmallVector<llvm::DenseSet<Operation *>> cones(numResults);
    for (auto [i, v] : llvm::enumerate(y.getOperands()))
      collectCombCone(v, b, cones[i]);
    for (unsigned k = 1; k < numResults; ++k) {
      const auto &prev = cones[resultOrder[k - 1]];
      unsigned best = k, bestOverlap = 0;
      for (unsigned i = k; i < numResults; ++i) {
        unsigned overlap = coneOverlap(cones[resultOrder[i]], prev);
        if (overlap > bestOverlap) {
          best = i;
          bestOverlap = overlap;
        }
      }
      std::rotate(resultOrder.begin() + k, resultOrder.begin() + best,
                  resultOrder.begin() + best + 1);
    }
  }
  llvm::DenseSet<Operation *> emitted;
  for (unsigned i : resultOrder) {
    Value v = y.getOperand(i);
    if (failed(emitCombCone(v, b, emitted, os, nt, placement, delayLoopLines,
                            structName)))
      return failure();
    const llvm::SmallVector<LaneMark> *resultMarks = nullptr;
    if (laneMarks) {
      auto it = laneMarks->find({idx, static_cast<unsigned>(i)});
      if (it != laneMarks->end())
        resultMarks = &it->second;
    }
    emitCombResultPublish(comb, static_cast<unsigned>(i), v, os, nt,
                          schedule, combIndices, resultMarks,
                          opts.publishBranchThreshold);
  }
  for (Operation *op : combOps) {
    if (emitted.count(op))
      continue;
    if (failed(emitCombAssign(*op, os, nt, &placement, delayLoopLines, structName)))
      return failure();
  }
  os << "  }\n\n";
  return success();
}

static LogicalResult emitFunc(func::FuncOp f, llvm::raw_ostream &os,
                              const CppEmitterOptions &opts,
                              const ObservationPlans &probePlans) {
  NameTable nt;

  if (!f.isDeclaration() && !getFuncPlacementSummary(f))
      return f.emitError(
          "C++ member placement missing; run pyc-cpp-placement before emit");

  if (!llvm::hasSingleElement(f.getBody()))
    return f.emitError("C++ emitter currently supports single-block functions only");
  auto schedule = readEmissionSchedule(f);
  if (failed(schedule))
    return failure();

  Block &top = f.getBody().front();

  std::string structName = sanitizeId(f.getSymName());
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
  std::vector<std::string> inNames;
  inNames.reserve(f.getNumArguments());
  std::vector<std::string> inCanon;
  inCanon.reserve(f.getNumArguments());
  std::vector<std::string> outNames;
  outNames.reserve(f.getNumResults());
  std::vector<std::string> outCanon;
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
    std::string init;  // non-empty only for top-level constants
  };
  std::vector<Decl> decls;
  decls.reserve(256);
  f.walk([&](Operation *op) {
    for (Value r : op->getResults()) {
      if (getValueCppStorage(r) != CppStorageKind::Struct)
        continue;
      std::string init;
      // A top-level constant never changes, so it is initialised here, once,
      // at construction, and nothing in eval() assigns it. Readers that take
      // its address before the first eval() (reg loops) see the value rather
      // than a zero-initialised Wire.
      if (isa<pyc::ConstantOp, arith::ConstantOp>(op))
        init = constantInitExpr(*op);
      decls.push_back(Decl{nt.get(r), r.getType(), std::move(init)});
    }
  });
  std::sort(decls.begin(), decls.end(), [](const Decl &a, const Decl &b) { return a.name < b.name; });
  for (const Decl &d : decls) {
    os << "  " << cppType(d.ty) << " " << d.name;
    if (d.init.empty())
      os << "{}";
    else
      os << " = " << d.init;
    os << ";\n";
  }
  os << "\n";

  // Sequential primitive instances.
  llvm::SmallVector<pyc::RegOp> regs;
  llvm::SmallVector<pyc::DelayLineOp> delayLines;
  llvm::SmallVector<pyc::DelayTapOp> delayTaps;
  llvm::SmallVector<pyc::FifoOp> fifos;
  llvm::SmallVector<pyc::AsyncMemNMOp> asyncMemNMs;
  llvm::SmallVector<pyc::SyncMemNMOp> syncMemNMs;
  llvm::SmallVector<pyc::AsyncFifoOp> asyncFifos;
  llvm::SmallVector<pyc::CdcSyncOp> cdcSyncs;
  llvm::SmallVector<pyc::InstanceOp> instances;
  llvm::SmallVector<pyc::CombOp> combs;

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
  llvm::DenseSet<Value> stateOutputs;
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
  llvm::DenseMap<int64_t, llvm::SmallVector<pyc::RegOp>> regLoopRegs;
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
  llvm::SmallVector<int64_t> regLoopIds;
  for (auto &kv : regLoopRegs)
    regLoopIds.push_back(kv.first);
  std::sort(regLoopIds.begin(), regLoopIds.end());
  // Loops that keep the two-phase compute/commit protocol.
  llvm::SmallVector<int64_t> phasedRegLoopIds;
  llvm::SmallVector<int64_t> fusedRegLoopIds;
  for (int64_t loopId : regLoopIds)
    (fusedRegLoops.count(loopId) ? fusedRegLoopIds : phasedRegLoopIds)
        .push_back(loopId);
  // Rewrite the reg list so the per-reg paths skip looped regs.
  regs.clear();
  for (pyc::RegOp r : unloopedRegs)
    regs.push_back(r);

  // DelayLoop buckets: key = (loop_id, depth); width is per-lane now.
  llvm::DenseMap<int64_t, llvm::SmallVector<pyc::DelayLineOp>> delayLoopLines;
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
  llvm::SmallVector<int64_t> delayLoopIds;
  for (auto &kv : delayLoopLines)
    delayLoopIds.push_back(kv.first);
  std::sort(delayLoopIds.begin(), delayLoopIds.end());
  delayLines.clear();
  for (pyc::DelayLineOp dl : unloopedDelays)
    delayLines.push_back(dl);

  // Reset hoisting: read each distinct reset signal once per rising edge and
  // let every loop group dispatch to reset/fast runtime verbs.
  llvm::SmallVector<Value, 4> loopResetSignals;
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
  llvm::DenseMap<int64_t, unsigned> phasedReset, delayReset, fusedReset;
  for (int64_t loopId : phasedRegLoopIds)
    phasedReset[loopId] = noteResetSignal(regLoopRegs[loopId].front().getRst());
  for (int64_t dbk : delayLoopIds)
    delayReset[dbk] = noteResetSignal(delayLoopLines[dbk].front().getRst());
  for (int64_t loopId : fusedRegLoopIds)
    fusedReset[loopId] = noteResetSignal(regLoopRegs[loopId].front().getRst());
  llvm::SmallVector<unsigned, 4> fusedResetSignals;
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
  auto delayBinding = [&](pyc::DelayLineOp delay)
      -> std::tuple<std::string, std::string, std::string> {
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
  };
  // Probe write-intent binding for a scalar reg: either its pycReg inst
  // (unlooped) or the owning RegLoop's lane storage. Returns the C++ text
  // for `&...pending` and the write-data storage. RegLoop lanes report q
  // itself (read after commit); unlooped regs keep the two-phase qNext.
  auto probePendingNext = [&](pyc::RegOp r) -> std::pair<std::string, std::string> {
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
  };
  auto delayKey = [&](pyc::DelayLineOp delay) { return nt.get(delay.getQ()); };
  auto delayTapKey = [&](pyc::DelayTapOp tap) { return nt.get(tap.getTap()); };
  auto fifoKey = [&](pyc::FifoOp f) { return nt.get(f.getInReady()); };
  auto memKey = [&](pyc::AsyncMemNMOp m) -> std::string {
    if (auto nameAttr = m.getName())
      return sanitizeId(*nameAttr);
    return m.getRdatas().empty() ? "" : nt.get(*m.getRdatas().begin());
  };
  llvm::DenseMap<Operation *, std::string> syncMemNMInstName;  // NM names, filled post-sort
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
  auto scheduleSlot = [&](Operation *op) -> uint64_t {
    if (!op || op->getNumResults() == 0)
      return std::numeric_limits<uint64_t>::max();
    auto it = schedule->valueToNode.find(op->getResult(0));
    if (it == schedule->valueToNode.end())
      return std::numeric_limits<uint64_t>::max();
    return schedule->nodes[it->second].slot;
  };
  auto sortBySchedule = [&](auto &operations) {
    llvm::stable_sort(operations, [&](auto lhs, auto rhs) {
      return scheduleSlot(lhs.getOperation()) < scheduleSlot(rhs.getOperation());
    });
  };
  sortBySchedule(fifos);
  sortBySchedule(asyncMemNMs);
  sortBySchedule(asyncFifos);
  sortBySchedule(combs);

  llvm::DenseMap<Operation *, unsigned> combIndex;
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
  bool evalGateOn = instances.empty() && combs.size() >= 16 &&
                    !readsStateDirectlyAny(fifos) &&
                    !readsStateDirectlyAny(asyncMemNMs) &&
                    !readsStateDirectlyAny(syncMemNMs) &&
                    !readsStateDirectlyAny(asyncFifos) &&
                    !readsStateDirectlyAny(cdcSyncs);
  llvm::SmallVector<unsigned> evalGateArgs;

  // Change-driven inputs use producer activity; external boundaries are polled.
  if (!combs.empty()) {
    os << "  // Per-comb input snapshots for change-driven evaluation.\n";
    for (auto [index, comb] : llvm::enumerate(combs)) {
      for (unsigned inputIndex : polledCombInputs(comb))
        os << "  " << cppType(comb.getInputs()[inputIndex].getType())
           << " _pyc_comb_" << index << "_input_" << inputIndex << "{};\n";
    }
    os << "\n";
  }

  if (!combs.empty()) {
    os << "  // Runtime-owned local fused-comb dirty set.\n";
    os << "  pyc::cpp::DirtyBitset<" << combs.size()
       << "> _pyc_comb_dirty{};\n";
    if (opts.combStats) {
      os << "  // Diagnostic counters (--comb-stats): real evaluations vs. "
         << "wasted wakes.\n";
      os << "  std::uint64_t _pyc_comb_stat_evals[" << combs.size()
         << "] = {};\n";
      os << "  std::uint64_t _pyc_comb_stat_wake_only[" << combs.size()
         << "] = {};\n";
    }
  }
  if (opts.combStats)
    os << "  std::uint64_t _pyc_comb_stat_passes = 0;  // fixpoint passes "
       << "that found the dirty set non-empty\n";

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

  struct InstInfo {
    pyc::InstanceOp op;
    func::FuncOp callee;
    pyc::ExtModuleOp ext;
    std::string member;
    std::string seg;
    std::string childType;
    std::vector<std::string> inPorts;
    std::vector<std::string> outPorts;
    std::vector<char> clockOnlyIn;
  };
  std::vector<InstInfo> instInfos;
  instInfos.reserve(instances.size());
  llvm::DenseMap<Operation *, unsigned> instIndex;
  ModuleOp mod = f->getParentOfType<ModuleOp>();
  if (!mod)
    return f.emitError("C++ emitter: missing parent module for instance resolution");
  std::vector<bool> instHasSequentialCallee{};
  std::vector<char> instBoundary{};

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
    // Parent side of the boundary protocol: a generated (non-ext) callee that
    // is stateful (so tick_commit() force-invalidates it) emits the output
    // bitmap and eval_state_only(); see isBoundaryChild below.
    for (const auto &ii : instInfos)
      instBoundary.push_back(!ii.ext && functionHasSequentialState(ii.callee, mod, seqMemo));
  }

  // Boundary dirty-bitmap protocol (child side). A parent that force-invalidates
  // a stateful child after every clock edge re-enters the child's eval() even
  // when the child's inputs are unchanged. Two facts let that re-entry be made
  // cheap, but only for a module that is *instantiated*: the top module has no
  // parent to read a bitmap, and its unconditional output stores are already
  // the right form.
  //   1. Output dirty bitmap: the child marks each output port whose value it
  //      actually changed; the parent sweeps only the marked ports.
  //   2. eval_state_only(): eval() minus the once-per-eval input-port relay,
  //      which is a no-op exactly when no input differs since the last eval().
  const bool isInstantiated = llvm::any_of(mod.getOps<func::FuncOp>(), [&](func::FuncOp g) {
    if (g.isDeclaration())
      return false;
    bool found = false;
    g.walk([&](pyc::InstanceOp inst) {
      auto calleeAttr = inst->getAttrOfType<FlatSymbolRefAttr>("callee");
      if (calleeAttr && calleeAttr.getValue() == f.getSymName()) {
        found = true;
        return WalkResult::interrupt();
      }
      return WalkResult::advance();
    });
    return found;
  });
  llvm::DenseMap<Operation *, SeqStateKind> boundarySeqMemo{};
  const bool isBoundaryChild =
      isInstantiated && functionHasSequentialState(f, mod, boundarySeqMemo);
  const unsigned outDirtyWords = isBoundaryChild
                                      ? static_cast<unsigned>((f.getNumResults() + 63) / 64)
                                      : 0u;

  auto instancePackedCacheWordCount = [&](const InstInfo &ii) -> unsigned {
    std::size_t words = 0;
    auto inst = ii.op;
    for (unsigned i = 0; i < inst.getNumOperands(); ++i) {
      if (i < ii.clockOnlyIn.size() && ii.clockOnlyIn[i])
        continue;
      words += packedWireWordCount(inst.getOperand(i).getType());
    }
    return static_cast<unsigned>(words);
  };

  // Medium fanout glue modules still explode into large TUs if they keep the
  // per-port versioned cache form. Prefer the exact packed-word cache once an
  // instance reaches moderate input width/count.
  constexpr unsigned kPackedInstanceCacheOperandThreshold = 12;
  constexpr unsigned kPackedInstanceCacheWordThreshold = 16;
  auto usePackedInstanceEvalCache = [&](const InstInfo &ii) -> bool {
    auto inst = ii.op;
    unsigned packedWords = instancePackedCacheWordCount(ii);
    return packedWords > 0 &&
           ((inst.getNumOperands() >= kPackedInstanceCacheOperandThreshold) ||
            (packedWords >= kPackedInstanceCacheWordThreshold));
  };

  llvm::DenseMap<Operation *, std::string> asyncMemNMInstName;
  {
    unsigned nmSeq = 0;
    for (auto mem : asyncMemNMs) {
      std::string instName = "am" + std::to_string(nmSeq++) + "_inst";
      if (auto nameAttr = mem.getName())
        instName = sanitizeId(*nameAttr);
      asyncMemNMInstName.try_emplace(mem.getOperation(), instName);
    }
  }

  auto isClockedExt = [](const InstInfo &ii) {
    pyc::InstanceOp inst = ii.op;
    return ii.ext && llvm::any_of(inst.getOperandTypes(), [](Type t) {
             return isa<pyc::ClockType>(t);
           });
  };
  os << "  static constexpr bool _pyc_has_fall = false";
  for (const InstInfo &ii : instInfos) {
    if (isClockedExt(ii))
      os << " || true";
    else if (!ii.ext)
      os << " || " << ii.childType << "::_pyc_has_fall";
  }
  os << ";\n";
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
      const bool memberBoundary =
          instIndex.count(inst.getOperation()) &&
          instBoundary[instIndex.lookup(inst.getOperation())];
      if (usePackedInstanceEvalCache(ii)) {
        os << "  std::array<std::uint64_t, " << instancePackedCacheWordCount(ii) << "> " << ii.member
           << "_eval_cache_words{};\n";
        if (memberBoundary) {
          // (A parallel parent keeps the two flags but never touches them: its
          // helper is not on the protocol; see boundaryInst. Deciding that here
          // would need hasFullTopo, which is computed later.)
          os << "  // Boundary protocol: set by tick_commit()'s forced invalidation,\n"
             << "  // cleared by the instance helper; gates the child's eval_state_only().\n"
             << "  bool " << ii.member << "_eval_cache_state_dirty = false;\n"
             << "  // True once the packed snapshot has been taken at least once.\n"
             << "  bool " << ii.member << "_eval_cache_was_valid = false;\n";
        }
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

  if (isBoundaryChild) {
    os << "  // Boundary output dirty bitmap (child side of the instance protocol).\n"
       << "  // Bit i is set while output port i holds a value the parent has not yet\n"
       << "  // copied; only this module's eval()/eval_state_only() set bits and only\n"
       << "  // the parent's instance helper clears them.\n"
       << "  std::array<std::uint64_t, " << outDirtyWords << "> _pyc_out_dirty{};\n\n";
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
  std::string fastClkName;
  bool fastClkUnique = true;
  auto noteFastClk = [&](Value clk) {
    std::string name = nt.get(clk);
    if (fastClkName.empty())
      fastClkName = std::move(name);
    else if (fastClkName != name)
      fastClkUnique = false;
  };
  for (auto r : regs)
    noteFastClk(r.getClk());
  for (auto delay : delayLines)
    noteFastClk(delay.getClk());
  for (int64_t loopId : regLoopIds)
    for (pyc::RegOp r : regLoopRegs[loopId])
      noteFastClk(r.getClk());
  const bool fastEdge = fastClkUnique && !fastClkName.empty();
  if (!fastEdge && !fusedRegLoopIds.empty())
    return f.emitError("tick-fuse loops require a single-clock fast edge");
  if (fastEdge) {
    os << "  bool _pyc_seq_armed = false;\n";
    os << "  bool _pyc_commit_needed = false;\n";
  }
  for (auto delay : delayLines) {
    unsigned w = bitWidth(delay.getQ().getType());
    if (w == 0)
      return delay.emitError("invalid delay_line width");
    auto depth = delay.getDepth();
    if (!depth)
      return delay.emitError("missing integer attribute `depth`");
    os << "  pyc::cpp::pycDelayLine<" << w << ", " << *depth << "> *" << nt.get(delay.getQ())
       << "_inst = nullptr;\n";
  }
  for (auto fifo : fifos) {
    unsigned w = bitWidth(fifo.getOutData().getType());
    if (w == 0)
      return fifo.emitError("invalid fifo width");
    auto depth = fifo.getDepth();
    if (!depth)
      return fifo.emitError("missing integer attribute `depth`");
    std::string instName = nt.get(fifo.getInReady()) + "_inst";
    os << "  pyc::cpp::pycFifo<" << w << ", " << *depth << "> " << instName << ";\n";
    os << "  bool " << instName << "_eval_cache_valid = false;\n";
    os << "  " << cppType(fifo.getInValid().getType()) << " " << instName << "_eval_cache_in_valid{};\n";
    os << "  std::uint64_t " << instName << "_eval_cache_in_valid_ver = 1ull;\n";
    os << "  std::uint64_t " << instName << "_eval_cache_in_valid_seen_ver = 0ull;\n";
    os << "  std::uint64_t " << instName << "_eval_cache_in_valid_fp = 0ull;\n";
    os << "  " << cppType(fifo.getInData().getType()) << " " << instName << "_eval_cache_in_data{};\n";
    os << "  std::uint64_t " << instName << "_eval_cache_in_data_ver = 1ull;\n";
    os << "  std::uint64_t " << instName << "_eval_cache_in_data_seen_ver = 0ull;\n";
    if (w <= 64)
      os << "  std::uint64_t " << instName << "_eval_cache_in_data_fp = 0ull;\n";
    os << "  " << cppType(fifo.getOutReady().getType()) << " " << instName << "_eval_cache_out_ready{};\n";
    os << "  std::uint64_t " << instName << "_eval_cache_out_ready_ver = 1ull;\n";
    os << "  std::uint64_t " << instName << "_eval_cache_out_ready_seen_ver = 0ull;\n";
    os << "  std::uint64_t " << instName << "_eval_cache_out_ready_fp = 0ull;\n";
  }
  for (auto mem : asyncMemNMs) {
    auto addrTy = dyn_cast<IntegerType>(mem.getRaddrs()[0].getType());
    auto dataTy = dyn_cast<IntegerType>(mem.getRdatas()[0].getType());
    if (!addrTy || !dataTy)
      return mem.emitError("C++ emitter only supports integer async_mem_nm types");
    unsigned addrW = addrTy.getWidth();
    unsigned dataW = dataTy.getWidth();
    if (addrW == 0)
      return mem.emitError("invalid async_mem_nm addr width");
    if (dataW == 0)
      return mem.emitError("invalid async_mem_nm data width");

    auto depth = mem.getDepth();
    if (!depth)
      return mem.emitError("missing integer attribute `depth`");
    unsigned rp = mem.getRens().size();
    unsigned wp = mem.getWvalids().size();

    std::string instName = asyncMemNMInstName.lookup(mem.getOperation());
    os << "  pyc::cpp::pycAsyncMemNM<" << addrW << ", " << dataW << ", " << *depth << ", " << rp
       << ", " << wp << "> *" << instName << " = nullptr;\n";
    os << "  bool " << instName << "_eval_cache_valid = false;\n";
    for (unsigned k = 0; k < rp; ++k) {
      os << "  " << cppType(mem.getRens()[k].getType()) << " " << instName
         << "_eval_cache_ren" << k << "{};\n";
      os << "  " << cppType(mem.getRaddrs()[k].getType()) << " " << instName
         << "_eval_cache_raddr" << k << "{};\n";
    }
  }
  for (auto mem : syncMemNMs) {
    auto addrTy = dyn_cast<IntegerType>(mem.getRaddrs()[0].getType());
    auto dataTy = dyn_cast<IntegerType>(mem.getRdatas()[0].getType());
    if (!addrTy || !dataTy)
      return mem.emitError("C++ emitter only supports integer sync_mem_nm types");
    unsigned addrW = addrTy.getWidth();
    unsigned dataW = dataTy.getWidth();
    if (addrW == 0)
      return mem.emitError("invalid sync_mem_nm addr width");
    if (dataW == 0)
      return mem.emitError("invalid sync_mem_nm data width");

    auto depth = mem.getDepth();
    if (!depth)
      return mem.emitError("missing integer attribute `depth`");
    unsigned rp = mem.getRens().size();
    unsigned wp = mem.getWvalids().size();

    std::string instName = syncMemNMInstName.lookup(mem.getOperation());
    os << "  pyc::cpp::pycSyncMemNM<" << addrW << ", " << dataW << ", " << *depth << ", " << rp
       << ", " << wp << ", "
       << (mem.getReadMode() == "old" ? "true" : "false")
       << "> *" << instName << " = nullptr;\n";
  }
  for (auto fifo : asyncFifos) {
    unsigned w = bitWidth(fifo.getOutData().getType());
    if (w == 0 || w > 64)
      return fifo.emitError("C++ emitter only supports async_fifo widths 1..64 in the prototype");
    auto depth = fifo.getDepth();
    if (!depth)
      return fifo.emitError("missing integer attribute `depth`");
    std::string instName = nt.get(fifo.getInReady()) + "_inst";
    os << "  pyc::cpp::pycAsyncFifo<" << w << ", " << *depth << "> " << instName << ";\n";
    os << "  bool " << instName << "_eval_cache_valid = false;\n";
    os << "  " << cppType(fifo.getInRst().getType()) << " " << instName << "_eval_cache_in_rst{};\n";
    os << "  std::uint64_t " << instName << "_eval_cache_in_rst_ver = 1ull;\n";
    os << "  std::uint64_t " << instName << "_eval_cache_in_rst_seen_ver = 0ull;\n";
    os << "  std::uint64_t " << instName << "_eval_cache_in_rst_fp = 0ull;\n";
    os << "  " << cppType(fifo.getOutRst().getType()) << " " << instName << "_eval_cache_out_rst{};\n";
    os << "  std::uint64_t " << instName << "_eval_cache_out_rst_ver = 1ull;\n";
    os << "  std::uint64_t " << instName << "_eval_cache_out_rst_seen_ver = 0ull;\n";
    os << "  std::uint64_t " << instName << "_eval_cache_out_rst_fp = 0ull;\n";
    os << "  " << cppType(fifo.getInValid().getType()) << " " << instName << "_eval_cache_in_valid{};\n";
    os << "  std::uint64_t " << instName << "_eval_cache_in_valid_ver = 1ull;\n";
    os << "  std::uint64_t " << instName << "_eval_cache_in_valid_seen_ver = 0ull;\n";
    os << "  std::uint64_t " << instName << "_eval_cache_in_valid_fp = 0ull;\n";
    os << "  " << cppType(fifo.getInData().getType()) << " " << instName << "_eval_cache_in_data{};\n";
    os << "  std::uint64_t " << instName << "_eval_cache_in_data_ver = 1ull;\n";
    os << "  std::uint64_t " << instName << "_eval_cache_in_data_seen_ver = 0ull;\n";
    if (w <= 64)
      os << "  std::uint64_t " << instName << "_eval_cache_in_data_fp = 0ull;\n";
    os << "  " << cppType(fifo.getOutReady().getType()) << " " << instName << "_eval_cache_out_ready{};\n";
    os << "  std::uint64_t " << instName << "_eval_cache_out_ready_ver = 1ull;\n";
    os << "  std::uint64_t " << instName << "_eval_cache_out_ready_seen_ver = 0ull;\n";
    os << "  std::uint64_t " << instName << "_eval_cache_out_ready_fp = 0ull;\n";
  }
  for (auto s : cdcSyncs) {
    unsigned w = bitWidth(s.getOut().getType());
    if (w == 0 || w > 64)
      return s.emitError("C++ emitter only supports cdc_sync widths 1..64 in the prototype");
    std::uint64_t stages = 2;
    if (auto st = s->getAttrOfType<IntegerAttr>("stages"))
      stages = st.getValue().getZExtValue();
    os << "  pyc::cpp::pycCdcSync<" << w << ", " << stages << "> " << nt.get(s.getOut()) << "_inst;\n";
  }
  os << "  bool _pyc_sim_fast_enable = false;\n";
  os << "\n";
  os << "  static bool _pyc_parse_bool_env(const char *name, bool dflt = false) {\n";
  os << "    const char *v = std::getenv(name);\n";
  os << "    if (!v || !*v)\n";
  os << "      return dflt;\n";
  os << "    if (v[0] == '0')\n";
  os << "      return false;\n";
  os << "    if (v[0] == '1')\n";
  os << "      return true;\n";
  os << "    return dflt;\n";
  os << "  }\n\n";
  os << "  void _pyc_init_runtime_controls() {\n";
  os << "    _pyc_sim_fast_enable = _pyc_parse_bool_env(\"PYC_SIM_FAST\", false);\n";
  os << "  }\n\n";

  const bool hasPrimitiveBindings =
      !regs.empty() || !delayLines.empty() || !syncMemNMs.empty() || !asyncMemNMs.empty();
  if (hasPrimitiveBindings) {
    os << "  void _pyc_validate_primitive_bindings() const {\n";
    for (auto r : regs)
      os << "    if (!" << nt.get(r.getQ()) << "_inst) { std::cerr << \"pyc null reg binding: " << nt.get(r.getQ())
         << "_inst\" << \"\\n\"; std::abort(); }\n";
    for (auto delay : delayLines)
      os << "    if (!" << nt.get(delay.getQ()) << "_inst) { std::cerr << \"pyc null delay_line binding: "
         << nt.get(delay.getQ()) << "_inst\" << \"\\n\"; std::abort(); }\n";
    for (auto mem : asyncMemNMs) {
      std::string instName = asyncMemNMInstName.lookup(mem.getOperation());
      os << "    if (!" << instName << ") { std::cerr << \"pyc null async_mem_nm binding: " << instName
         << "\" << \"\\n\"; std::abort(); }\n";
    }
    for (auto mem : syncMemNMs) {
      std::string instName = syncMemNMInstName.lookup(mem.getOperation());
      os << "    if (!" << instName << ") { std::cerr << \"pyc null sync_mem_nm binding: " << instName
         << "\" << \"\\n\"; std::abort(); }\n";
    }
    os << "  }\n\n";
  }

  // Constructor (wire members default-initialize to 0).
  os << "  " << structName << "()";
  bool firstInit = true;
  for (auto fifo : fifos) {
    os << (firstInit ? " :\n" : ",\n");
    firstInit = false;
    unsigned w = bitWidth(fifo.getOutData().getType());
    auto depth = *fifo.getDepth();
    (void)w;
    (void)depth;
    os << "      " << nt.get(fifo.getInReady()) << "_inst(" << nt.get(fifo.getClk()) << ", " << nt.get(fifo.getRst())
       << ", " << nt.get(fifo.getInValid()) << ", " << nt.get(fifo.getInReady()) << ", " << nt.get(fifo.getInData())
       << ", " << nt.get(fifo.getOutValid()) << ", " << nt.get(fifo.getOutReady()) << ", " << nt.get(fifo.getOutData())
       << ")";
  }
  for (auto fifo : asyncFifos) {
    os << (firstInit ? " :\n" : ",\n");
    firstInit = false;
    os << "      " << nt.get(fifo.getInReady()) << "_inst(" << nt.get(fifo.getInClk()) << ", " << nt.get(fifo.getInRst())
       << ", " << nt.get(fifo.getInValid()) << ", " << nt.get(fifo.getInReady()) << ", " << nt.get(fifo.getInData())
       << ", " << nt.get(fifo.getOutClk()) << ", " << nt.get(fifo.getOutRst()) << ", " << nt.get(fifo.getOutValid())
       << ", " << nt.get(fifo.getOutReady()) << ", " << nt.get(fifo.getOutData()) << ")";
  }
  for (auto s : cdcSyncs) {
    os << (firstInit ? " :\n" : ",\n");
    firstInit = false;
    os << "      " << nt.get(s.getOut()) << "_inst(" << nt.get(s.getClk()) << ", " << nt.get(s.getRst()) << ", "
       << nt.get(s.getIn()) << ", " << nt.get(s.getOut()) << ")";
  }
  os << " {\n";
  if (!combs.empty()) {
    // The only guarantee that every comb runs on its first eval.
    os << "    for (unsigned _pyc_id = 0; _pyc_id < " << combs.size()
       << "u; ++_pyc_id)\n";
    os << "      _pyc_comb_dirty.mark(_pyc_id);\n";
  }
  for (auto r : regs) {
    unsigned w = bitWidth(r.getQ().getType());
    if (w == 0)
      return r.emitError("invalid reg width");
    os << "    " << nt.get(r.getQ()) << "_inst = new pyc::cpp::pycReg<" << w << ">(";
    os << nt.get(r.getClk()) << ", " << nt.get(r.getRst()) << ", "
       << nt.get(r.getNext()) << ", " << nt.get(r.getInit()) << ", "
       << nt.get(r.getQ()) << ");\n";
  }
  for (int64_t loopId : regLoopIds) {
    // Very large constructors (flatten mode collapses every module into one)
    // can hit a clang codegen bug that silently drops the implicit default
    // construction of these members, leaving loop state uninitialized.
    // Re-run construction explicitly before the first registration.
    os << "    new (&" << regLoopName(loopId) << ") pyc::cpp::RegLoop();\n";
    os << "    " << regLoopName(loopId) << ".add_lanes({";
    bool firstLane = true;
    for (pyc::RegOp r : regLoopRegs[loopId]) {
      if (!firstLane)
        os << ", ";
      firstLane = false;
      const Type qTy = r.getQ().getType();
      os << "{" << firstLeafData(qTy, nt.get(r.getQ())) << ", "
         << firstLeafData(r.getNext().getType(), nt.get(r.getNext()))
         << ", &" << nt.get(r.getRst())
         << ", " << firstLeafData(r.getInit().getType(), nt.get(r.getInit()))
         << ", " << planeWords(qTy) << "u}";
    }
    os << "});\n";
  }
  for (int64_t dbk : delayLoopIds) {
    os << "    new (&delay_loop_" << dbk << ") pyc::cpp::DelayLoop();\n";
    os << "    delay_loop_" << dbk << ".add_lanes({";
    bool firstDL = true;
    for (pyc::DelayLineOp dl : delayLoopLines[dbk]) {
      if (!firstDL)
        os << ", ";
      firstDL = false;
      auto da = dl.getDepth();
      const unsigned words =
          (bitWidth(dl.getQ().getType()) + 63u) / 64u;
      os << "{" << nt.get(dl.getQ()) << ".data(), " << nt.get(dl.getNext())
         << ".data(), &" << nt.get(dl.getRst())
         << ", " << nt.get(dl.getInit()) << ".data(), "
         << *da << "u, " << words << "u}";
    }
    os << "});\n";
  }
  for (auto delay : delayLines) {
    unsigned w = bitWidth(delay.getQ().getType());
    auto depth = *delay.getDepth();
    os << "    " << nt.get(delay.getQ()) << "_inst = new pyc::cpp::pycDelayLine<" << w << ", " << depth
       << ">(";
    os << nt.get(delay.getClk()) << ", " << nt.get(delay.getRst()) << ", "
       << nt.get(delay.getNext()) << ", " << nt.get(delay.getInit()) << ", " << nt.get(delay.getQ()) << ");\n";
  }
  for (auto mem : syncMemNMs) {
    auto addrTy = dyn_cast<IntegerType>(mem.getRaddrs()[0].getType());
    auto dataTy = dyn_cast<IntegerType>(mem.getRdatas()[0].getType());
    if (!addrTy || !dataTy)
      return mem.emitError("C++ emitter only supports integer sync_mem_nm types");
    unsigned addrW = addrTy.getWidth();
    unsigned dataW = dataTy.getWidth();
    auto depth = mem.getDepth();
    if (!depth)
      return mem.emitError("missing integer attribute `depth`");
    unsigned rp = mem.getRens().size();
    unsigned wp = mem.getWvalids().size();
    std::string instName = syncMemNMInstName.lookup(mem.getOperation());
    auto joinNames = [&](auto range) {
      std::string s;
      for (auto v : range) {
        if (!s.empty()) s += ", ";
        s += "&" + nt.get(v);
      }
      return s;
    };
    os << "    {\n";
    os << "      static const pyc::cpp::Wire<1> *const nm_rens_" << instName << "[] = {" << joinNames(mem.getRens()) << "};\n";
    os << "      static const pyc::cpp::Wire<" << addrW << "> *const nm_ras_" << instName << "[] = {" << joinNames(mem.getRaddrs()) << "};\n";
    os << "      pyc::cpp::Wire<" << dataW << "> *const nm_rds_" << instName << "[] = {" << joinNames(mem.getRdatas()) << "};\n";
    os << "      static const pyc::cpp::Wire<1> *const nm_wvs_" << instName << "[] = {" << joinNames(mem.getWvalids()) << "};\n";
    os << "      static const pyc::cpp::Wire<" << addrW << "> *const nm_was_" << instName << "[] = {" << joinNames(mem.getWaddrs()) << "};\n";
    os << "      static const pyc::cpp::Wire<" << dataW << "> *const nm_wds_" << instName << "[] = {" << joinNames(mem.getWdatas()) << "};\n";
    os << "      static const pyc::cpp::Wire<" << ((dataW + 7) / 8) << "> *const nm_wss_" << instName << "[] = {" << joinNames(mem.getWstrbs()) << "};\n";
    std::string initArg;
    if (auto initAttr = mem.getInit()) {
      auto initBytes = decodeMemInitBytes(*initAttr);
      if (!initBytes)
        return mem.emitError("invalid init hex for sync_mem_nm");
      unsigned entryBytes = (dataW + 7) / 8;
      unsigned words = (dataW + 63) / 64;
      os << "      static constexpr std::uint64_t nm_init_" << instName << "["
         << (*depth * words) << "] = {";
      for (std::uint64_t e = 0; e < *depth; ++e) {
        for (unsigned w = 0; w < words; ++w) {
          std::uint64_t val = 0;
          unsigned byteBase = w * 8;
          unsigned byteCount = std::min(8u, entryBytes - byteBase);
          for (unsigned b = 0; b < byteCount; ++b) {
            std::size_t idx = static_cast<std::size_t>(e) * entryBytes + byteBase + b;
            if (idx < initBytes->size())
              val |= static_cast<std::uint64_t>((*initBytes)[idx]) << (8 * b);
          }
          os << "0x" << llvm::utohexstr(val) << "ull, ";
        }
      }
      os << "};\n";
      initArg = ", nm_init_" + instName;
    }
    os << "      " << instName << " = new pyc::cpp::pycSyncMemNM<" << addrW << ", " << dataW << ", " << *depth
       << ", " << rp << ", " << wp << ", "
       << (mem.getReadMode() == "old" ? "true" : "false") << ">("
       << nt.get(mem.getClk()) << ", "
       << "nm_rens_" << instName << ", nm_ras_" << instName << ", nm_rds_" << instName << ", "
       << "nm_wvs_" << instName << ", nm_was_" << instName << ", nm_wds_" << instName << ", nm_wss_" << instName
       << initArg << ");\n";
    os << "    }\n";
  }
  for (auto mem : asyncMemNMs) {
    auto addrTy = dyn_cast<IntegerType>(mem.getRaddrs()[0].getType());
    auto dataTy = dyn_cast<IntegerType>(mem.getRdatas()[0].getType());
    if (!addrTy || !dataTy)
      return mem.emitError("C++ emitter only supports integer async_mem_nm types");
    unsigned addrW = addrTy.getWidth();
    unsigned dataW = dataTy.getWidth();
    auto depthO = mem.getDepth();
    if (!depthO)
      return mem.emitError("missing integer attribute `depth`");
    const int64_t depth = *depthO;
    unsigned rp = mem.getRens().size();
    unsigned wp = mem.getWvalids().size();
    std::string instName = asyncMemNMInstName.lookup(mem.getOperation());
    auto joinNames = [&](auto range) {
      std::string names;
      for (auto v : range) {
        if (!names.empty()) names += ", ";
        names += "&" + nt.get(v);
      }
      return names;
    };
    std::string initArg;
    if (auto initAttr = mem.getInit()) {
      auto initBytes = decodeMemInitBytes(*initAttr);
      if (!initBytes)
        return mem.emitError("invalid init hex for async_mem_nm");
      os << "      static constexpr std::uint8_t nm_init_" << instName << "["
         << depth << "] = {";
      for (auto b : *initBytes)
        os << "0x" << llvm::utohexstr(static_cast<unsigned>(b)) << ", ";
      os << "};\n";
      initArg = ", nm_init_" + instName;
    }
    os << "    {\n";
    os << "      static const pyc::cpp::Wire<1> *const nm_rens_" << instName << "[] = {" << joinNames(mem.getRens()) << "};\n";
    os << "      static const pyc::cpp::Wire<" << addrW << "> *const nm_ras_" << instName << "[] = {" << joinNames(mem.getRaddrs()) << "};\n";
    os << "      pyc::cpp::Wire<" << dataW << "> *const nm_rds_" << instName << "[] = {" << joinNames(mem.getRdatas()) << "};\n";
    os << "      static const pyc::cpp::Wire<1> *const nm_wvs_" << instName << "[] = {" << joinNames(mem.getWvalids()) << "};\n";
    os << "      static const pyc::cpp::Wire<" << addrW << "> *const nm_was_" << instName << "[] = {" << joinNames(mem.getWaddrs()) << "};\n";
    os << "      static const pyc::cpp::Wire<" << dataW << "> *const nm_wds_" << instName << "[] = {" << joinNames(mem.getWdatas()) << "};\n";
    os << "      static const pyc::cpp::Wire<" << (dataW / 8) << "> *const nm_wss_" << instName << "[] = {" << joinNames(mem.getWstrbs()) << "};\n";
    os << "      " << instName << " = new pyc::cpp::pycAsyncMemNM<" << addrW << ", " << dataW << ", " << depth
       << ", " << rp << ", " << wp << ">("
       << nt.get(mem.getClk()) << ", "
       << "nm_rens_" << instName << ", nm_ras_" << instName << ", nm_rds_" << instName << ", "
       << "nm_wvs_" << instName << ", nm_was_" << instName << ", nm_wds_" << instName << ", nm_wss_" << instName
       << initArg << ");\n";
    os << "    }\n";
  }
  if (hasPrimitiveBindings)
    os << "    _pyc_validate_primitive_bindings();\n";
  os << "    _pyc_init_runtime_controls();\n";
  if (!fusedRegLoopIds.empty() && !combs.empty())
    os << "    _pyc_fused_register();\n";
  os << "    #ifdef PYC_ENABLE_CTOR_EVAL\n";
  os << "    eval();\n";
  os << "    #endif\n";
  os << "  }\n\n";

  // Build the lane -> producer-result table for fused loops, plus the
  // always-marked lanes (next value has no comb producer). Every fused lane must
  // be classified; an unknown producer is a hard error, never a silent skip.
  // Each fused loop gets its own mark array: its lanes are a separate index
  // space, so one loop's marks must never be read by another.
  struct LoopMarkInfo {
    std::string array;
    llvm::SmallVector<std::pair<unsigned, std::uint64_t>, 16> always;
    std::size_t lanes = 0;
    std::size_t words = 0;
  };
  LaneMarkTable laneMarkTable;
  llvm::DenseMap<int64_t, LoopMarkInfo> loopMarks;
  std::size_t laneMarkWords = 0;
  std::size_t pendingWords = 0;
  std::vector<std::uint64_t> fusedVisit;
  bool visitEvery = false;
  if (!fusedRegLoopIds.empty()) {
    // Attribute a lane to the comb that produces its next value by matching the
    // emitted symbol: names are minted from the original producer, so a lane
    // whose next value is a forwarding pyc.wire still carries the comb's name.
    // (Classifying by getDefiningOp() misses exactly those lanes.)
    llvm::StringMap<std::pair<unsigned, unsigned>> resultNameToComb;
    for (auto [i, comb] : llvm::enumerate(combs)) {
      for (auto [ri, res] : llvm::enumerate(comb.getResults()))
        resultNameToComb[nt.get(res)] = {static_cast<unsigned>(i),
                                         static_cast<unsigned>(ri)};
    }
    // The walk visits a fused loop only when its bit in _pyc_fused_pending is
    // set: a comb result arms the loops it feeds at its own publish, and a
    // reset group is armed when its reset signal asserts or releases.
    pendingWords = (fusedRegLoopIds.size() + 63u) / 64u;
    llvm::DenseMap<std::pair<unsigned, unsigned>, std::vector<std::uint64_t>>
        pendingArms;
    auto armPending = [&](std::pair<unsigned, unsigned> publish,
                          std::size_t job) {
      auto it = pendingArms.try_emplace(publish, pendingWords, 0).first;
      it->second[job / 64u] |= std::uint64_t{1} << (job % 64u);
    };
    for (auto [job, loopId] : llvm::enumerate(fusedRegLoopIds)) {
      LoopMarkInfo &info = loopMarks[loopId];
      info.array = "_pyc_lane_marks_" + std::to_string(loopId);
      unsigned lane = 0;
      for (pyc::RegOp r : regLoopRegs[loopId]) {
        Operation *def = r.getNext().getDefiningOp();
        unsigned ownerComb = 0;
        unsigned ownerResult = 0;
        bool hasOwner = false;
        {
          auto nameIt = resultNameToComb.find(nt.get(r.getNext()));
          if (nameIt != resultNameToComb.end()) {
            ownerComb = nameIt->second.first;
            ownerResult = nameIt->second.second;
            hasOwner = true;
          }
        }
        const unsigned word = lane / 64u;
        const std::uint64_t mask = std::uint64_t{1} << (lane % 64u);
        if (hasOwner) {
          armPending({ownerComb, ownerResult}, job);
          auto &into = laneMarkTable[{ownerComb, ownerResult}];
          if (!into.empty() && into.back().array == info.array &&
              into.back().word == word)
            into.back().mask |= mask;
          else
            into.push_back({info.array, word, mask});
        } else if (def == nullptr || isa<pyc::ConstantOp>(def) ||
                   isa<pyc::DelayTapOp>(def) || isa<pyc::InstanceOp>(def) ||
                   isa<pyc::SyncMemNMOp>(def) || isa<pyc::AsyncMemNMOp>(def) ||
                   isa<pyc::WireOp>(def)) {
          if (!info.always.empty() && info.always.back().first == word)
            info.always.back().second |= mask;
          else
            info.always.push_back({word, mask});
        } else {
          return def->emitError(
              "fused lane next-value has no comb producer and is not a "
              "known always-marked producer (constant/delay tap/instance/memory/"
              "wire); refusing to generate a marked walk that would miss it");
        }
        ++lane;
      }
      info.lanes = lane;
      info.words = (lane + 63u) / 64u;
      laneMarkWords = std::max<std::size_t>(laneMarkWords, info.words);
    }
    if (laneMarkWords == 0)
      return f.emitError("fused register loop has no lanes");
    for (auto &[publish, words] : pendingArms) {
      auto &into = laneMarkTable[publish];
      for (unsigned w = 0; w < pendingWords; ++w)
        if (words[w] != 0)
          into.push_back({"_pyc_fused_pending", w, words[w]});
    }
    fusedVisit.assign(pendingWords, 0);
    for (int64_t loopId : fusedRegLoopIds) {
      const LoopMarkInfo &info = loopMarks[loopId];
      os << "  std::array<std::uint64_t, " << info.words << "> " << info.array
         << "{};\n";
    }
    // Fused loops commit through one table-driven walk: a static table of loop
    // pointers plus the per-loop mark/wake data replaces one emitted block per
    // loop in tick_sample.
    if (!combs.empty()) {
      os << "  std::array<pyc::cpp::RegLoop *, " << fusedRegLoopIds.size()
         << "> _pyc_fused_loops{};\n";
      os << "  std::array<std::uint64_t, " << pendingWords
         << "> _pyc_fused_pending{};\n";
      for (unsigned rk : fusedResetSignals) {
        std::vector<std::uint64_t> mask(pendingWords, 0);
        for (auto [job, loopId] : llvm::enumerate(fusedRegLoopIds))
          if (fusedReset.lookup(loopId) == rk)
            mask[job / 64u] |= std::uint64_t{1} << (job % 64u);
        os << "  static constexpr std::array<std::uint64_t, " << pendingWords
           << "> _pyc_fused_rst_mask_" << rk << "{{";
        llvm::interleaveComma(mask, os, [&](std::uint64_t m) {
          os << "0x" << llvm::utohexstr(m) << "ull";
        });
        os << "}};\n";
        os << "  bool _pyc_fused_rst_cache_" << rk << " = false;\n";
      }
      os << "  void _pyc_fused_register() {\n";
      unsigned job = 0;
      for (int64_t loopId : fusedRegLoopIds) {
        std::string loop = regLoopName(loopId);
        const LoopMarkInfo &markInfo = loopMarks[loopId];
        std::string wake = "_pyc_fused_wake_" + loop;
        std::string always = "_pyc_fused_always_" + std::to_string(loopId);
        llvm::SmallVector<unsigned> wakeOffsets;
        llvm::SmallVector<std::pair<unsigned, std::uint64_t>> wakeEntries;
        for (pyc::RegOp r : regLoopRegs[loopId]) {
          wakeOffsets.push_back(wakeEntries.size());
          collectFanoutWordMasks(r.getQ(), *schedule, combIndex, wakeEntries);
        }
        wakeOffsets.push_back(wakeEntries.size());
        if (!wakeEntries.empty()) {
          os << "    static constexpr pyc::cpp::FusedLaneWake<"
             << wakeOffsets.size() - 1 << ", " << wakeEntries.size() << "> "
             << wake << "{{{";
          llvm::interleaveComma(wakeOffsets, os,
                                [&](unsigned o) { os << o << "u"; });
          os << "}},{{";
          llvm::interleaveComma(wakeEntries, os, [&](const auto &e) {
            os << "{" << e.first << "u, 0x" << llvm::utohexstr(e.second)
               << "ull}";
          });
          os << "}}};\n";
          os << "    static constexpr std::array<std::pair<unsigned, "
                "std::uint64_t>, "
             << markInfo.always.size() << "> " << always << "{{\n";
          for (const auto &wm : markInfo.always)
            os << "        {" << wm.first << "u, 0x"
               << llvm::utohexstr(wm.second) << "ull},\n";
          os << "    }};\n";
        }
        const unsigned tailBits = static_cast<unsigned>(
            markInfo.lanes - (markInfo.words - 1) * 64u);
        const std::uint64_t tailMask =
            tailBits == 64 ? ~std::uint64_t{0}
                           : ((std::uint64_t{1} << tailBits) - 1);
        const unsigned pendingWord = job / 64u;
        const std::uint64_t pendingBit = std::uint64_t{1} << (job % 64u);
        if (!markInfo.always.empty() || wakeEntries.empty())
          fusedVisit[pendingWord] |= pendingBit;
        os << "    _pyc_fused_loops[" << job++ << "] = &" << loop << ";\n";
        os << "    " << loop << ".set_fused_commit(" << markInfo.array
           << ".data(), ";
        if (wakeEntries.empty()) {
          os << "nullptr, 0, nullptr, nullptr, " << markInfo.words
             << "u, 0x0ull";
        } else {
          os << always << ".data(), " << markInfo.always.size() << "u, " << wake
             << ".offsets.data(), " << wake << ".entries.data(), "
             << markInfo.words << "u, 0x" << llvm::utohexstr(tailMask)
             << "ull";
        }
        os << ", _pyc_fused_pending.data() + " << pendingWord << "u, 0x"
           << llvm::utohexstr(pendingBit) << "ull);\n";
      }
      // Every loop is visited once so its gate state starts current.
      for (unsigned w = 0; w + 1 < pendingWords; ++w)
        os << "    _pyc_fused_pending[" << w << "u] = ~std::uint64_t{0};\n";
      const unsigned tailBits =
          static_cast<unsigned>(fusedRegLoopIds.size() - (pendingWords - 1) * 64u);
      os << "    _pyc_fused_pending[" << pendingWords - 1 << "u] = 0x"
         << llvm::utohexstr(tailBits == 64 ? ~std::uint64_t{0}
                                           : ((std::uint64_t{1} << tailBits) - 1))
         << "ull;\n";
      os << "  }\n\n";
      visitEvery =
          llvm::any_of(fusedVisit, [](std::uint64_t w) { return w != 0; });
      if (visitEvery) {
        os << "  static constexpr std::array<std::uint64_t, " << pendingWords
           << "> _pyc_fused_visit{{";
        llvm::interleaveComma(fusedVisit, os, [&](std::uint64_t w) {
          os << "0x" << llvm::utohexstr(w) << "ull";
        });
        os << "}};\n";
      }
    }
  }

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
      if (it.second > 1) {
        if (opts.combStats)
          llvm::errs() << "[comb-stats] " << structName << ": no full topo "
                          "order, wire '"
                       << nt.get(it.first) << "' has " << it.second
                       << " assigns\n";
        return false;
      }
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

    if (out.size() != nodes.size()) {
      if (opts.combStats) {
        // Find one concrete cycle among the unordered ops: in the residual
        // graph every node still has an unordered predecessor, so a walk
        // that always follows such a predecessor must revisit a node.
        llvm::DenseSet<unsigned> done;
        for (unsigned n : out)
          done.insert(n);
        llvm::SmallVector<unsigned> predOf(nodes.size(), ~0u);
        for (auto [p, s] : llvm::enumerate(succ))
          for (unsigned t : s)
            if (!done.contains(p) && !done.contains(t))
              predOf[t] = p;
        llvm::SmallVector<unsigned> walk;
        llvm::DenseSet<unsigned> onWalk;
        unsigned cur = ~0u;
        for (auto [n, op] : llvm::enumerate(nodes))
          if (!done.contains(n) && predOf[n] != ~0u) {
            cur = n;
            break;
          }
        while (cur != ~0u && !onWalk.contains(cur)) {
          walk.push_back(cur);
          onWalk.insert(cur);
          cur = predOf[cur];
        }
        if (cur != ~0u) {
          // The predecessor walk above may splice edges into a "cycle" that
          // is not closed in the real graph (predOf keeps only one edge per
          // node).  Verify by collecting the strongly connected component
          // that contains the closing node; that is the real cycle set.
          llvm::BitVector inComp(nodes.size());
          llvm::SmallVector<unsigned> stackF, stackB;
          llvm::DenseSet<unsigned> seenF, seenB;
          stackF.push_back(cur);
          stackB.push_back(cur);
          seenF.insert(cur);
          seenB.insert(cur);
          auto predsOf = [&](unsigned t) {
            llvm::SmallVector<unsigned, 4> ps;
            for (auto [p, ss] : llvm::enumerate(succ))
              if (llvm::is_contained(ss, t))
                ps.push_back(p);
            return ps;
          };
          while (!stackF.empty()) {
            unsigned u = stackF.back();
            stackF.pop_back();
            for (unsigned v : succ[u])
              if (seenF.insert(v).second)
                stackF.push_back(v);
          }
          while (!stackB.empty()) {
            unsigned u = stackB.back();
            stackB.pop_back();
            for (unsigned v : predsOf(u))
              if (seenB.insert(v).second)
                stackB.push_back(v);
          }
          for (unsigned n = 0, e = static_cast<unsigned>(nodes.size()); n != e; ++n)
            if (seenF.contains(n) && seenB.contains(n))
              inComp.set(n);
          unsigned compSize = inComp.count();
          llvm::errs() << "[comb-stats] " << structName
                       << ": strongly connected component of " << compSize
                       << " ops (real combinational cycle). First 12 by "
                          "block order, with inputs:\n";
          unsigned shown = 0;
          for (auto [n, op] : llvm::enumerate(nodes)) {
            if (!inComp.test(n) || shown++ == 12)
              continue;
            Operation *m = nodes[n];
            std::string res = m->getNumResults() ? nt.get(m->getResult(0)) : std::string("-");
            std::string callee;
            if (auto inst = dyn_cast<pyc::InstanceOp>(m))
              callee = inst.getCallee().str();
            llvm::errs() << "    " << m->getName() << " " << res
                         << (callee.empty() ? "" : " @" + callee);
            if (auto a = dyn_cast<pyc::AssignOp>(m))
              llvm::errs() << " dst=" << nt.get(a.getDst()) << " src=" << nt.get(a.getSrc());
            else if (auto c = dyn_cast<pyc::CombOp>(m)) {
              llvm::errs() << " in=[";
              unsigned k = 0;
              llvm::interleaveComma(c.getInputs(), llvm::errs(), [&](Value v) {
                if (k++ == 10) {
                  llvm::errs() << "...";
                  return;
                }
                if (k > 11)
                  return;
                llvm::errs() << nt.get(v) << "<-"
                             << (v.getDefiningOp()
                                     ? std::string(v.getDefiningOp()->getName().stripDialect())
                                     : std::string("arg"));
              });
              llvm::errs() << "] nops=" << std::distance(c.getBody().begin(), c.getBody().end());
            }
            llvm::errs() << "\n";
          }
        }
      }
      return false;
    }

    for (unsigned idx : out)
      ordered.push_back(nodes[idx]);
    return true;
  };

  llvm::SmallVector<Operation *> fullOrdered;
  // Polled combs that are evaluated once per eval(), at its entry, instead
  // of on every dispatch: eval_comb_pass() and every SCC part that lists
  // them skip these. Only filled in the partial-schedule branch below.
  llvm::DenseSet<Operation *> oncePerEval;
  // Port-only polled combs, for every schedule (oncePerEval is filled only in
  // the partial-schedule branch). A boundary child's eval_state_only() skips
  // exactly these: with no input changed since the last eval(), each is a
  // re-copy of identical port values that wakes nothing.
  llvm::DenseSet<Operation *> portOnlyCombs;
  if (isBoundaryChild) {
    for (Operation &op : top) {
      auto comb = dyn_cast<pyc::CombOp>(op);
      if (!comb || !hasDirtyPolledBoundaryInput(comb))
        continue;
      if (llvm::all_of(comb.getInputs(), [](Value input) {
            if (isa<BlockArgument>(input))
              return true;
            Operation *def = input.getDefiningOp();
            return def && isa<pyc::ConstantOp, arith::ConstantOp>(def);
          }))
        portOnlyCombs.insert(comb.getOperation());
    }
  }
  // Set while emitting eval_state_only(); see emitEvalNode's polled branch.
  bool skipPortRelay = false;
  bool hasFullTopo = topoOrder(/*includePrims=*/true, fullOrdered);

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
  for (Operation &op : top) {
    if (isa<func::ReturnOp>(op) || isa<pyc::WireOp>(op))
      continue;
    if (blockOrder)
      ordered.push_back(&op);
    // Invariant across every dispatch of one eval(): a polled comb whose
    // inputs are all module ports or constants. Ports are set by the caller
    // before eval and nothing inside a dispatch can change them, so a later
    // dispatch would only re-compare identical values. Its result publishes
    // still mark their fanout, which the first dispatch consumes.
    //
    // Invariant only if *every* input is a module port or a constant: a wire
    // input is not invariant even when its driver is dirty-driven -- the
    // driver may be a comb that runs later inside the same dispatch, and
    // hoisting the reader would then leave it stale (comb_false_cycle.mlir).
    auto comb = dyn_cast<pyc::CombOp>(op);
    if (!comb || !hasDirtyPolledBoundaryInput(comb))
      continue;
    if (llvm::all_of(comb.getInputs(), [](Value input) {
          if (isa<BlockArgument>(input))
            return true;
          Operation *def = input.getDefiningOp();
          return def && isa<pyc::ConstantOp, arith::ConstantOp>(def);
        }))
      oncePerEval.insert(comb.getOperation());
  }
  // Early-out gate. When every statement this pass emits is the guarded
  // dispatch of a comb in one dirty word, the whole body is dead whenever
  // that word is clean, and one probe replaces walking each guard. On Rocket
  // (35 combs, word 0 only) the word is clean on 62.5% of the 5.4 calls per
  // cycle. Measured on Rocket stim_2M with perf stat (instruction count is
  // bit-exact across runs): instructions -0.50%, branches -2.3%; cycles and
  // branch-misses are within run-to-run noise. The saving is bounded by the
  // pass's own share of cycles (~2%), which is why this is a small win.
  // Only valid with nothing else to run: a plain wire op, a polled comb, an
  // assert or the block-order loop must execute regardless of dirty state, so
  // any of them disables the gate.
  if (!blockOrder) {
    bool gateable = true;
    int64_t gateWord = -1;
    for (Operation *op : ordered) {
      if (auto comb = dyn_cast<pyc::CombOp>(*op)) {
        // A comb hoisted to eval() entry emits nothing in this pass: it does
        // not gate. (It is also hasDirtyPolledBoundaryInput, so test first.)
        if (oncePerEval.contains(op))
          continue;
        // Polled here on every call regardless of dirty state: not gateable.
        if (hasDirtyPolledBoundaryInput(comb)) {
          gateable = false;
          break;
        }
        const int64_t w = static_cast<int64_t>(combIndex.lookup(op)) / 64;
        if (gateWord < 0)
          gateWord = w;
        else if (w != gateWord) {
          gateable = false;
          break;
        }
        continue;
      }
      // Anything else that emits a statement must run regardless of dirty
      // state, so it disables the gate.
      const bool silent =
          isa<pyc::ConstantOp, arith::ConstantOp, pyc::DelayTapOp,
              pyc::FifoOp, pyc::AsyncFifoOp, pyc::AsyncMemNMOp, pyc::SyncMemNMOp,
              pyc::CdcSyncOp, pyc::InstanceOp, pyc::RegOp, pyc::DelayLineOp,
              func::ReturnOp, pyc::WireOp>(op) ||
          (isa<pyc::AssignOp>(*op) &&
           getValueCppStorage(cast<pyc::AssignOp>(*op).getDst()) == CppStorageKind::Alias);
      if (!silent) {
        gateable = false;
        break;
      }
    }
    if (gateable && gateWord >= 0)
      os << "    if (_pyc_comb_dirty.wordClean(" << gateWord << "u)) return;\n";
  }
  if (blockOrder) {
    // Delay taps keep their value for the whole call, so they are read once
    // ahead of the passes. (Constants are default member initialisers.)
    for (Operation *op : ordered)
      if (isa<pyc::DelayTapOp>(*op))
        if (failed(emitCombAssign(*op, os, nt, /*ps=*/nullptr, &delayLoopLines)))
          return failure();
    // Block order may wake a comb that already ran, so one pass can leave the
    // design stale; repeat until every wake has been consumed. The loop is
    // inside this function, so "before the loop" is "once per eval()".
    if (!oncePerEval.empty())
      os << "    // Eval-invariant work: port-only partitions.\n";
    for (Operation *op : ordered)
      if (oncePerEval.contains(op))
        emitGuardedCombCall(cast<pyc::CombOp>(op), combIndex.lookup(op),
                            "    ", os, nt, opts.combStats);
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
      // A comb hoisted to eval() entry (oncePerEval) is not dispatched
      // here at all; word -1 also keeps it from joining or bridging a run.
      if (!hasDirtyPolledBoundaryInput(comb) && !oncePerEval.contains(op))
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
      if (oncePerEval.contains(comb.getOperation())) {
        // Already polled at eval() entry; its inputs cannot change here, and
        // it was left out of every dispatch run (see combGuardWordOf).
        ++opIdx;
        continue;
      }
      if (opts.combStats && hasDirtyPolledBoundaryInput(comb)) {
        // Why this comb is called unconditionally: the kinds of inputs that
        // are not dirty-driven, so no producer marks it.
        llvm::StringMap<unsigned> pollKinds;
        for (Value input : comb.getInputs()) {
          if (isDirtyDrivenCombInput(input))
            continue;
          Operation *p = input.getDefiningOp();
          ++pollKinds[p ? std::string(p->getName().stripDialect())
                        : std::string("port")];
        }
        llvm::errs() << "[comb-stats] " << structName << ": comb " << index
                     << " polled: ";
        llvm::interleaveComma(pollKinds, llvm::errs(),
                              [](const auto &kv) {
                                llvm::errs() << kv.getKey() << "x" << kv.getValue();
                              });
        llvm::errs() << "\n";
      }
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
        emitGuardedCombCall(comb, index, "    ", os, nt, opts.combStats);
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
      // combs, and downstream combs regardless of dirty state. It is never
      // part of a dispatch run, so it is already outside every guard.
      if (isa<arith::ConstantOp, pyc::ConstantOp>(*op)) {
        // A default member initialiser: never assigned in eval code.
        ++opIdx;
        continue;
      }
      if (blockOrder && isa<pyc::DelayTapOp>(*op)) {
        // Read once before the fixpoint loop (see above).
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
    if (opts.combStats)
      os << "    ++_pyc_comb_stat_passes;\n";
    os << "    if (_pyc_iter >= " << (combs.size() + 2) << "u) {\n";
    os << "      std::cerr << \"pyc eval_comb_pass failed to converge\" << \"\\n\";\n";
    os << "      std::abort();\n";
    os << "    }\n";
    os << "    }\n";
  }
  os << "  }\n\n";
  } // !hasFullTopo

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
  const bool parallelInstances = requestedInstances >= 2 && hasFullTopo &&
                                 instInfos.size() >= 2 &&
                                 instInfos.size() <= kMaxParallelInstances;
  const unsigned parallelThreads = parallelInstances ? requestedInstances : 0u;
  const unsigned wakeWords =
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
  llvm::DenseMap<Operation *, unsigned> opStage;
  unsigned parallelStageCount = 0;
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

  llvm::SmallVector<std::string> instanceEvalHelperNames;
  instanceEvalHelperNames.reserve(instInfos.size());
  for (unsigned idx = 0; idx < instInfos.size(); ++idx) {
    std::string helperName = "eval_instance_cached_" + std::to_string(idx);
    instanceEvalHelperNames.push_back(helperName);
  }

  auto emitInstanceEvalHelperDefinition = [&](const InstInfo &ii, llvm::StringRef helperName) {
    auto inst = ii.op;
    bool usePackedCache = usePackedInstanceEvalCache(ii);
    os << "  inline bool " << helperName << "(";
    if (parallelInstances)
      os << "std::uint64_t *_pyc_wake";
    os << ") {\n";
    os << "    bool _pyc_inst_changed = false;\n";
    os << "    #ifdef PYC_DISABLE_INSTANCE_EVAL_CACHE\n";
    for (unsigned i = 0; i < inst.getNumOperands(); ++i) {
      std::string inValue = nt.get(inst.getOperand(i));
      os << "    " << ii.member << "->" << ii.inPorts[i] << " = " << inValue << ";\n";
    }
    os << "    " << ii.member << "->eval();\n";
    os << "    _pyc_inst_changed = true;\n";
    os << "    #else\n";
    std::string changedFlag = ii.member + "_eval_cache_changed";
    os << "    bool " << changedFlag << " = !" << ii.member << "_eval_cache_valid;\n";
    auto clockOnlyIn = [&](unsigned i) {
      return i < ii.clockOnlyIn.size() && ii.clockOnlyIn[i];
    };
    auto emitClockOnlyAssigns = [&](llvm::StringRef indent) {
      for (unsigned i = 0; i < inst.getNumOperands(); ++i) {
        if (!clockOnlyIn(i))
          continue;
        os << indent << ii.member << "->" << ii.inPorts[i] << " = "
           << nt.get(inst.getOperand(i)) << ";\n";
      }
    };
    if (usePackedCache) {
      // Boundary-protocol instance: split "cache invalid" from "inputs changed"
      // so a state-only re-entry (parent's tick_commit() invalidated us, no
      // input differs) can take the child's eval_state_only() instead of a
      // full eval(). The child's register commits woke the combs that read
      // them, so its dispatch still runs; only the port relay is skipped.
      const bool boundaryInst =
          instBoundary[instIndex.lookup(ii.op)] && !parallelInstances;
      std::string inputsChanged;
      os << "    std::array<std::uint64_t, " << instancePackedCacheWordCount(ii) << "> _pyc_inputs{};\n";
      os << "    std::size_t _pyc_inputs_off = 0;\n";
      for (unsigned i = 0; i < inst.getNumOperands(); ++i) {
        if (clockOnlyIn(i))
          continue;
        std::string inValue = nt.get(inst.getOperand(i));
        os << "    pyc::cpp::appendPackedWireWords(_pyc_inputs, _pyc_inputs_off, " << inValue << ");\n";
      }
      if (boundaryInst) {
        inputsChanged = ii.member + "_eval_cache_inputs_changed";
        os << "    const bool " << inputsChanged << " = (" << ii.member
           << "_eval_cache_words != _pyc_inputs);\n";
        os << "    // First-ever call has no meaningful snapshot: `was_valid` gates that.\n";
        os << "    const bool " << ii.member << "_eval_cache_state_only = " << changedFlag
           << " && !" << inputsChanged << " && " << ii.member << "_eval_cache_state_dirty && "
           << ii.member << "_eval_cache_was_valid;\n";
        os << "    " << changedFlag << " = " << changedFlag << " || " << inputsChanged << ";\n";
      } else {
        os << "    if (!" << changedFlag << " && (" << ii.member << "_eval_cache_words != _pyc_inputs)) " << changedFlag
           << " = true;\n";
      }
      os << "    if (" << changedFlag << ") {\n";
      for (unsigned i = 0; i < inst.getNumOperands(); ++i) {
        std::string inValue = nt.get(inst.getOperand(i));
        os << "      " << ii.member << "->" << ii.inPorts[i] << " = " << inValue << ";\n";
      }
      if (boundaryInst) {
        os << "      if (" << ii.member << "_eval_cache_state_only) {\n";
        os << "        " << ii.member << "->eval_state_only();\n";
        os << "      } else {\n";
        os << "        " << ii.member << "->eval();\n";
        os << "      }\n";
      } else {
        os << "      " << ii.member << "->eval();\n";
      }
      os << "      " << ii.member << "_eval_cache_words = _pyc_inputs;\n";
      os << "    } else {\n";
      emitClockOnlyAssigns("      ");
      os << "    }\n";
      os << "    _pyc_inst_changed = " << changedFlag << ";\n";
      os << "    " << ii.member << "_eval_cache_valid = true;\n";
      if (boundaryInst) {
        os << "    " << ii.member << "_eval_cache_was_valid = true;\n";
        os << "    " << ii.member << "_eval_cache_state_dirty = false;\n";
      }
      os << "    #endif\n";
    } else {
      os << "    #ifndef PYC_DISABLE_VERSIONED_INPUT_CACHE\n";
      for (unsigned i = 0; i < inst.getNumOperands(); ++i) {
        if (clockOnlyIn(i))
          continue;
        std::string cacheName = ii.member + "_eval_cache_in_" + std::to_string(i);
        std::string inValue = nt.get(inst.getOperand(i));
        std::string verName = ii.member + "_eval_cache_in_ver_" + std::to_string(i);
        std::string seenName = ii.member + "_eval_cache_in_seen_ver_" + std::to_string(i);
        unsigned inW = bitWidth(inst.getOperand(i).getType());
        os << "    if (" << ii.member << "_eval_cache_valid) {\n";
        if (inW <= 64) {
          std::string fpName = ii.member + "_eval_cache_in_fp_" + std::to_string(i);
          os << "      std::uint64_t _pyc_fp_" << i << " = static_cast<std::uint64_t>(" << inValue << ".value());\n";
          os << "      if (" << fpName << " != _pyc_fp_" << i << ") {\n";
          os << "        " << fpName << " = _pyc_fp_" << i << ";\n";
          os << "        " << cacheName << " = " << inValue << ";\n";
          os << "        ++" << verName << ";\n";
          os << "      }\n";
        } else {
          os << "      if (" << cacheName << " != " << inValue << ") {\n";
          os << "        " << cacheName << " = " << inValue << ";\n";
          os << "        ++" << verName << ";\n";
          os << "      }\n";
        }
        os << "    } else {\n";
        os << "      " << cacheName << " = " << inValue << ";\n";
        if (inW <= 64) {
          std::string fpName = ii.member + "_eval_cache_in_fp_" + std::to_string(i);
          os << "      " << fpName << " = static_cast<std::uint64_t>(" << inValue << ".value());\n";
        }
        os << "      ++" << verName << ";\n";
        os << "    }\n";
        os << "    if (!" << changedFlag << " && (" << seenName << " != " << verName << ")) " << changedFlag
           << " = true;\n";
        os << "    " << seenName << " = " << verName << ";\n";
      }
      os << "    if (" << changedFlag << ") {\n";
      emitClockOnlyAssigns("      ");
      for (unsigned i = 0; i < inst.getNumOperands(); ++i) {
        if (clockOnlyIn(i))
          continue;
        std::string cacheName = ii.member + "_eval_cache_in_" + std::to_string(i);
        os << "      " << ii.member << "->" << ii.inPorts[i] << " = " << cacheName << ";\n";
      }
      os << "      " << ii.member << "->eval();\n";
      os << "    } else {\n";
      emitClockOnlyAssigns("      ");
      os << "    }\n";
      os << "    #else\n";
      for (unsigned i = 0; i < inst.getNumOperands(); ++i) {
        if (clockOnlyIn(i))
          continue;
        std::string cacheName = ii.member + "_eval_cache_in_" + std::to_string(i);
        std::string inValue = nt.get(inst.getOperand(i));
        os << "    if (!" << changedFlag << " && (" << cacheName << " != " << inValue << ")) " << changedFlag
           << " = true;\n";
      }
      os << "    if (" << changedFlag << ") {\n";
      for (unsigned i = 0; i < inst.getNumOperands(); ++i) {
        if (clockOnlyIn(i))
          continue;
        std::string cacheName = ii.member + "_eval_cache_in_" + std::to_string(i);
        std::string inValue = nt.get(inst.getOperand(i));
        os << "      " << ii.member << "->" << ii.inPorts[i] << " = " << inValue << ";\n";
        os << "      " << cacheName << " = " << inValue << ";\n";
      }
      emitClockOnlyAssigns("      ");
      os << "      " << ii.member << "->eval();\n";
      os << "    } else {\n";
      emitClockOnlyAssigns("      ");
      os << "    }\n";
      os << "    #endif\n";
      os << "    _pyc_inst_changed = " << changedFlag << ";\n";
      os << "    " << ii.member << "_eval_cache_valid = true;\n";
      os << "    #endif\n";
    }
    // The current IR does not carry a callee output-to-input dependency
    // summary. Keep the conservative child input cache/eval, then publish each
    // output independently and wake only its local direct-comb users.
    os << "    bool _pyc_inst_output_changed = false;\n";
    // With the cache on, a child that was not re-evaluated has not written
    // its output ports since the last sweep: a parent writes only a child's
    // inputs, and only the child's eval() writes its outputs. Every compare
    // below would come out equal, so return before the sweep. The parallel
    // build's helper is safe to leave early as well: its caller zero-initialises
    // _pyc_wake and merges only nonzero words. The no-cache build always
    // re-evaluates and has no changedFlag, so it keeps the sweep.
    os << "    #ifndef PYC_DISABLE_INSTANCE_EVAL_CACHE\n";
    os << "    if (!" << changedFlag << ") {\n";
    os << "      _pyc_inst_changed = false;\n";
    os << "      return false;\n";
    os << "    }\n";
    os << "    #endif\n";
    // Publish one child output into our copy and wake its direct-comb users.
    // Used verbatim by the scalar sweep and, per set bit, by the bitmap sweep.
    auto emitOneOutputSweep = [&](unsigned i) {
      Value result = inst.getResult(i);
      std::string resultName = nt.get(result);
      std::string childOutput = ii.member + "->" + ii.outPorts[i];
      if (isPlainEmittedName(resultName)) {
        os << "    {\n";
        os << "      const std::uint64_t _pyc_inst_ch = 0 - "
              "static_cast<std::uint64_t>("
           << resultName << " != " << childOutput << ");\n";
        os << "      " << resultName << " = " << childOutput << ";\n";
        os << "      _pyc_inst_output_changed |= (_pyc_inst_ch != 0);\n";
        emitMetadataCombFanout(result, os, *schedule, combIndex, nt, "      ",
                               parallelInstances, "_pyc_inst_ch");
        os << "    }\n";
        return;
      }
      os << "    if (" << resultName << " != " << childOutput << ") {\n";
      os << "      " << resultName << " = " << childOutput << ";\n";
      os << "      _pyc_inst_output_changed = true;\n";
      emitMetadataCombFanout(result, os, *schedule, combIndex, nt, "      ",
                             parallelInstances);
      os << "    }\n";
    };
    // Boundary-protocol instance: the child left a bit for every output it
    // changed since our last sweep, so visit only those ports. The per-port
    // compare stays: it decides whether *our* copy moved (and thus the
    // fixed point) exactly as before; the bitmap only decides which ports to
    // look at. Invariant it relies on: only the child writes its output
    // ports, it sets a bit on every write that changes one, and we clear the
    // bitmap after copying -- so an unmarked port equals our copy.
    const bool boundarySweep =
        instBoundary[instIndex.lookup(ii.op)] && !parallelInstances && usePackedCache;
    if (boundarySweep) {
      const unsigned words = static_cast<unsigned>((inst.getNumResults() + 63) / 64);
      os << "    #ifndef PYC_DISABLE_INSTANCE_EVAL_CACHE\n";
      os << "    std::uint64_t _pyc_out_dirty[" << words << "];\n";
      for (unsigned w = 0; w < words; ++w) {
        os << "    _pyc_out_dirty[" << w << "] = " << ii.member << "->_pyc_out_dirty[" << w << "];\n";
        os << "    " << ii.member << "->_pyc_out_dirty[" << w << "] = 0;\n";
      }
      for (unsigned w = 0; w < words; ++w) {
        os << "    if (_pyc_out_dirty[" << w << "] != 0) {\n";
        os << "      for (std::uint64_t _pyc_bits = _pyc_out_dirty[" << w
           << "]; _pyc_bits != 0; _pyc_bits &= _pyc_bits - 1) {\n";
        os << "        switch (__builtin_ctzll(_pyc_bits)) {\n";
        for (unsigned i = w * 64; i < std::min<unsigned>(inst.getNumResults(), (w + 1) * 64); ++i) {
          os << "        case " << (i % 64) << ": {\n";
          emitOneOutputSweep(i);
          os << "        } break;\n";
        }
        os << "        }\n";
        os << "      }\n";
        os << "    }\n";
      }
      os << "    #else\n";
      for (unsigned i = 0; i < inst.getNumResults(); ++i)
        emitOneOutputSweep(i);
      os << "    #endif\n";
    } else {
      for (unsigned i = 0; i < inst.getNumResults(); ++i)
        emitOneOutputSweep(i);
    }
    // The fixed-point fallback converges on semantic output changes.
    os << "    _pyc_inst_changed = _pyc_inst_output_changed;\n";
    os << "    return _pyc_inst_changed;\n";
    os << "  }\n\n";
  };

  for (unsigned idx = 0; idx < instInfos.size(); ++idx)
    emitInstanceEvalHelperDefinition(instInfos[idx], instanceEvalHelperNames[idx]);

  auto emitInstanceEvalWithCache =
      [&](const InstInfo &ii, llvm::StringRef indent, llvm::StringRef changedAnyVar = llvm::StringRef()) {
    auto it = instIndex.find(const_cast<pyc::InstanceOp &>(ii.op).getOperation());
    if (it == instIndex.end())
      return;
    llvm::StringRef helperName = instanceEvalHelperNames[it->second];
    if (parallelInstances) {
      // Sequential call site of a wake-deferring helper: buffer the fanout
      // words, then merge them into the shared dirty set in order.
      os << indent << "{\n";
      os << indent << "  std::uint64_t _pyc_wake[" << wakeWords << "] = {};\n";
      if (!changedAnyVar.empty())
        os << indent << "  if (" << helperName << "(_pyc_wake)) " << changedAnyVar << " = true;\n";
      else
        os << indent << "  " << helperName << "(_pyc_wake);\n";
      if (!combs.empty()) {
        os << indent << "  for (unsigned _pyc_w = 0; _pyc_w < " << wakeWords << "u; ++_pyc_w)\n";
        os << indent << "    if (_pyc_wake[_pyc_w]) _pyc_comb_dirty.markWordUnchecked(_pyc_w, _pyc_wake[_pyc_w]);\n";
      }
      os << indent << "}\n";
    } else if (!changedAnyVar.empty()) {
      os << indent << "if (" << helperName << "()) " << changedAnyVar << " = true;\n";
    } else {
      os << indent << helperName << "();\n";
    }
  };

  auto emitPrimitiveOutputSnapshots =
      [&](ArrayRef<Value> outputs, llvm::StringRef indent,
          llvm::StringRef prefix) {
        // Primitive APIs update bound output wires by reference. Snapshot
        // those values around the existing cache/eval path so dirty fanout is
        // based on semantic output changes, while fallback convergence remains
        // conservatively driven by the primitive input cache.
        for (auto [i, output] : llvm::enumerate(outputs))
          if (hasMetadataCombFanout(output, *schedule, combIndex))
            os << indent << "const auto " << prefix << "_" << i << " = "
               << nt.get(output) << ";\n";
      };
  auto emitPrimitiveOutputWake =
      [&](ArrayRef<Value> outputs, llvm::StringRef indent,
          llvm::StringRef prefix) {
        for (auto [i, output] : llvm::enumerate(outputs))
          emitGuardedMetadataCombFanout(
              std::string(prefix.str()) + "_" + std::to_string(i) + " != " +
                  nt.get(output),
              output, os, *schedule, combIndex, nt, indent);
      };

  auto emitFifoEvalWithCache =
      [&](pyc::FifoOp fifo, llvm::StringRef indent, llvm::StringRef changedAnyVar = llvm::StringRef()) {
    std::string instName = nt.get(fifo.getInReady()) + "_inst";
    std::string changedFlag = instName + "_eval_cache_changed";
    std::string inValid = nt.get(fifo.getInValid());
    std::string inData = nt.get(fifo.getInData());
    std::string outReady = nt.get(fifo.getOutReady());
    unsigned dataW = bitWidth(fifo.getInData().getType());
    llvm::SmallVector<Value> outputs{fifo.getInReady(), fifo.getOutValid(),
                                     fifo.getOutData()};
    std::string outputSnapshot = "_pyc_" + instName + "_output_before";
    emitPrimitiveOutputSnapshots(outputs, indent, outputSnapshot);
    os << indent << "#ifdef PYC_DISABLE_PRIMITIVE_EVAL_CACHE\n";
    os << indent << instName << ".eval();\n";
    if (!changedAnyVar.empty())
      os << indent << changedAnyVar << " = true;\n";
    os << indent << "#else\n";
    os << indent << "#ifndef PYC_DISABLE_VERSIONED_INPUT_CACHE\n";
    os << indent << "bool " << changedFlag << " = !" << instName << "_eval_cache_valid;\n";
    os << indent << "if (" << instName << "_eval_cache_valid) {\n";
    os << indent << "  std::uint64_t _pyc_fp_v = static_cast<std::uint64_t>(" << inValid << ".value());\n";
    os << indent << "  if (" << instName << "_eval_cache_in_valid_fp != _pyc_fp_v) {\n";
    os << indent << "    " << instName << "_eval_cache_in_valid_fp = _pyc_fp_v;\n";
    os << indent << "    " << instName << "_eval_cache_in_valid = " << inValid << ";\n";
    os << indent << "    ++" << instName << "_eval_cache_in_valid_ver;\n";
    os << indent << "  }\n";
    if (dataW <= 64) {
      os << indent << "  std::uint64_t _pyc_fp_d = static_cast<std::uint64_t>(" << inData << ".value());\n";
      os << indent << "  if (" << instName << "_eval_cache_in_data_fp != _pyc_fp_d) {\n";
      os << indent << "    " << instName << "_eval_cache_in_data_fp = _pyc_fp_d;\n";
      os << indent << "    " << instName << "_eval_cache_in_data = " << inData << ";\n";
      os << indent << "    ++" << instName << "_eval_cache_in_data_ver;\n";
      os << indent << "  }\n";
    } else {
      os << indent << "  if (" << instName << "_eval_cache_in_data != " << inData << ") {\n";
      os << indent << "    " << instName << "_eval_cache_in_data = " << inData << ";\n";
      os << indent << "    ++" << instName << "_eval_cache_in_data_ver;\n";
      os << indent << "  }\n";
    }
    os << indent << "  std::uint64_t _pyc_fp_r = static_cast<std::uint64_t>(" << outReady << ".value());\n";
    os << indent << "  if (" << instName << "_eval_cache_out_ready_fp != _pyc_fp_r) {\n";
    os << indent << "    " << instName << "_eval_cache_out_ready_fp = _pyc_fp_r;\n";
    os << indent << "    " << instName << "_eval_cache_out_ready = " << outReady << ";\n";
    os << indent << "    ++" << instName << "_eval_cache_out_ready_ver;\n";
    os << indent << "  }\n";
    os << indent << "} else {\n";
    os << indent << "  " << instName << "_eval_cache_in_valid = " << inValid << ";\n";
    os << indent << "  " << instName << "_eval_cache_in_valid_fp = static_cast<std::uint64_t>(" << inValid << ".value());\n";
    os << indent << "  ++" << instName << "_eval_cache_in_valid_ver;\n";
    os << indent << "  " << instName << "_eval_cache_in_data = " << inData << ";\n";
    if (dataW <= 64)
      os << indent << "  " << instName << "_eval_cache_in_data_fp = static_cast<std::uint64_t>(" << inData << ".value());\n";
    os << indent << "  ++" << instName << "_eval_cache_in_data_ver;\n";
    os << indent << "  " << instName << "_eval_cache_out_ready = " << outReady << ";\n";
    os << indent << "  " << instName << "_eval_cache_out_ready_fp = static_cast<std::uint64_t>(" << outReady
       << ".value());\n";
    os << indent << "  ++" << instName << "_eval_cache_out_ready_ver;\n";
    os << indent << "}\n";
    os << indent << "if (!" << changedFlag << " && (" << instName << "_eval_cache_in_valid_seen_ver != " << instName
       << "_eval_cache_in_valid_ver)) " << changedFlag << " = true;\n";
    os << indent << "if (!" << changedFlag << " && (" << instName << "_eval_cache_in_data_seen_ver != " << instName
       << "_eval_cache_in_data_ver)) " << changedFlag << " = true;\n";
    os << indent << "if (!" << changedFlag << " && (" << instName << "_eval_cache_out_ready_seen_ver != " << instName
       << "_eval_cache_out_ready_ver)) " << changedFlag << " = true;\n";
    os << indent << instName << "_eval_cache_in_valid_seen_ver = " << instName << "_eval_cache_in_valid_ver;\n";
    os << indent << instName << "_eval_cache_in_data_seen_ver = " << instName << "_eval_cache_in_data_ver;\n";
    os << indent << instName << "_eval_cache_out_ready_seen_ver = " << instName << "_eval_cache_out_ready_ver;\n";
    os << indent << "#else\n";
    os << indent << "bool " << changedFlag << " = !" << instName << "_eval_cache_valid;\n";
    os << indent << "if (!" << changedFlag << " && (" << instName << "_eval_cache_in_valid != " << inValid << ")) "
       << changedFlag << " = true;\n";
    os << indent << "if (!" << changedFlag << " && (" << instName << "_eval_cache_in_data != " << inData << ")) "
       << changedFlag << " = true;\n";
    os << indent << "if (!" << changedFlag << " && (" << instName << "_eval_cache_out_ready != " << outReady
       << ")) " << changedFlag << " = true;\n";
    os << indent << "#endif\n";
    os << indent << "if (" << changedFlag << ") " << instName << ".eval();\n";
    if (!changedAnyVar.empty())
      os << indent << "if (" << changedFlag << ") " << changedAnyVar << " = true;\n";
    os << indent << "#ifdef PYC_DISABLE_VERSIONED_INPUT_CACHE\n";
    os << indent << "if (" << changedFlag << ") {\n";
    os << indent << "  " << instName << "_eval_cache_in_valid = " << inValid << ";\n";
    os << indent << "  " << instName << "_eval_cache_in_data = " << inData << ";\n";
    os << indent << "  " << instName << "_eval_cache_out_ready = " << outReady << ";\n";
    os << indent << "}\n";
    os << indent << "#endif\n";
    os << indent << instName << "_eval_cache_valid = true;\n";
    os << indent << "#endif\n";
    emitPrimitiveOutputWake(outputs, indent, outputSnapshot);
  };

  auto emitAsyncFifoEvalWithCache =
      [&](pyc::AsyncFifoOp fifo, llvm::StringRef indent, llvm::StringRef changedAnyVar = llvm::StringRef()) {
    std::string instName = nt.get(fifo.getInReady()) + "_inst";
    std::string changedFlag = instName + "_eval_cache_changed";
    std::string inRst = nt.get(fifo.getInRst());
    std::string outRst = nt.get(fifo.getOutRst());
    std::string inValid = nt.get(fifo.getInValid());
    std::string inData = nt.get(fifo.getInData());
    std::string outReady = nt.get(fifo.getOutReady());
    llvm::SmallVector<Value> outputs{fifo.getInReady(), fifo.getOutValid(),
                                     fifo.getOutData()};
    std::string outputSnapshot = "_pyc_" + instName + "_output_before";
    emitPrimitiveOutputSnapshots(outputs, indent, outputSnapshot);
    os << indent << "#ifdef PYC_DISABLE_PRIMITIVE_EVAL_CACHE\n";
    os << indent << instName << ".eval();\n";
    if (!changedAnyVar.empty())
      os << indent << changedAnyVar << " = true;\n";
    os << indent << "#else\n";
    os << indent << "bool " << changedFlag << " = !" << instName << "_eval_cache_valid;\n";
    os << indent << "if (!" << changedFlag << " && (" << instName << "_eval_cache_in_rst != " << inRst << ")) "
       << changedFlag << " = true;\n";
    os << indent << "if (!" << changedFlag << " && (" << instName << "_eval_cache_out_rst != " << outRst << ")) "
       << changedFlag << " = true;\n";
    os << indent << "if (!" << changedFlag << " && (" << instName << "_eval_cache_in_valid != " << inValid
       << ")) " << changedFlag << " = true;\n";
    os << indent << "if (!" << changedFlag << " && (" << instName << "_eval_cache_in_data != " << inData
       << ")) " << changedFlag << " = true;\n";
    os << indent << "if (!" << changedFlag << " && (" << instName << "_eval_cache_out_ready != " << outReady
       << ")) " << changedFlag << " = true;\n";
    os << indent << "if (" << changedFlag << ") " << instName << ".eval();\n";
    if (!changedAnyVar.empty())
      os << indent << "if (" << changedFlag << ") " << changedAnyVar << " = true;\n";
    os << indent << "if (" << changedFlag << ") {\n";
    os << indent << "  " << instName << "_eval_cache_in_rst = " << inRst << ";\n";
    os << indent << "  " << instName << "_eval_cache_out_rst = " << outRst << ";\n";
    os << indent << "  " << instName << "_eval_cache_in_valid = " << inValid << ";\n";
    os << indent << "  " << instName << "_eval_cache_in_data = " << inData << ";\n";
    os << indent << "  " << instName << "_eval_cache_out_ready = " << outReady << ";\n";
    os << indent << "}\n";
    os << indent << instName << "_eval_cache_valid = true;\n";
    os << indent << "#endif\n";
    emitPrimitiveOutputWake(outputs, indent, outputSnapshot);
  };

  auto emitAsyncMemEvalWithCache =
      [&](pyc::AsyncMemNMOp mem, llvm::StringRef indent, llvm::StringRef changedAnyVar = llvm::StringRef()) {
    std::string instName = asyncMemNMInstName.lookup(mem.getOperation());
    std::string changedFlag = instName + "_eval_cache_changed";
    llvm::SmallVector<Value> outputs(mem.getRdatas().begin(), mem.getRdatas().end());
    std::string outputSnapshot = "_pyc_" + instName + "_output_before";
    emitPrimitiveOutputSnapshots(outputs, indent, outputSnapshot);
    os << indent << "#ifdef PYC_DISABLE_PRIMITIVE_EVAL_CACHE\n";
    os << indent << instName << "->eval();\n";
    if (!changedAnyVar.empty())
      os << indent << changedAnyVar << " = true;\n";
    os << indent << "#else\n";
    os << indent << "bool " << changedFlag << " = !" << instName << "_eval_cache_valid;\n";
    for (unsigned k = 0; k < mem.getRens().size(); ++k) {
      os << indent << "if (!" << changedFlag << " && (" << instName << "_eval_cache_ren" << k
         << " != " << nt.get(mem.getRens()[k]) << ")) " << changedFlag << " = true;\n";
      os << indent << "if (!" << changedFlag << " && (" << instName << "_eval_cache_raddr" << k
         << " != " << nt.get(mem.getRaddrs()[k]) << ")) " << changedFlag << " = true;\n";
    }
    os << indent << "if (" << changedFlag << ") " << instName << "->eval();\n";
    if (!changedAnyVar.empty())
      os << indent << "if (" << changedFlag << ") " << changedAnyVar << " = true;\n";
    os << indent << "if (" << changedFlag << ") {\n";
    for (unsigned k = 0; k < mem.getRens().size(); ++k) {
      os << indent << "  " << instName << "_eval_cache_ren" << k << " = " << nt.get(mem.getRens()[k]) << ";\n";
      os << indent << "  " << instName << "_eval_cache_raddr" << k << " = " << nt.get(mem.getRaddrs()[k]) << ";\n";
    }
    os << indent << "}\n";
    os << indent << instName << "_eval_cache_valid = true;\n";
    os << indent << "#endif\n";
    emitPrimitiveOutputWake(outputs, indent, outputSnapshot);
  };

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
      if (oncePerEval.contains(comb.getOperation())) {
        // Polled once at eval() entry; its inputs (ports, constants) cannot
        // change between dispatches of the same eval().
        return success();
      }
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
        // eval_state_only(): a port-only comb is the input-port relay; with no
        // input changed it re-copies identical values, so leave it out.
        if (skipPortRelay && portOnlyCombs.contains(comb.getOperation()))
          return success();
        emitGuardedCombCall(comb, index, indent, os, nt, opts.combStats);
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
      if (isa<arith::ConstantOp, pyc::ConstantOp>(*op))
        // A default member initialiser: never assigned in eval code.
        return success();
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
    // A boundary child emits eval() inline so eval_state_only() can share the
    // same emitEvalNode line (and drop the relay from it).
    if (isBoundaryChild)
      evalTopoChunkNodes = ~0u;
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
      if (isBoundaryChild) {
        // Boundary children: the parent sweeps outputs through the boundary
        // bitmap, so a port that changed must leave a bit behind.
        os << indent << "if (" << outNames[i] << " != " << nt.get(v) << ") { "
           << outNames[i] << " = " << nt.get(v) << "; _pyc_out_dirty[" << (i / 64)
           << "] |= 0x" << llvm::utohexstr(1ull << (i % 64)) << "ull; }\n";
        continue;
      }
      if (isPlainEmittedName(outNames[i])) {
        os << indent << outNames[i] << " = " << nt.get(v) << ";\n";
        continue;
      }
      os << indent << "if (" << outNames[i] << " != " << nt.get(v) << ") "
         << outNames[i] << " = " << nt.get(v) << ";\n";
    }
  };

  // eval() body, shared with eval_state_only() (see isBoundaryChild). The
  // only difference is `skipPortRelay`, which emitEvalNode consults for
  // port-only polled combs (the input-port relay).
  auto emitEvalMethod = [&](const char *methodName, bool withRelay) -> LogicalResult {
  skipPortRelay = !withRelay;
  os << "  void " << methodName << "() {\n";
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
    // Partial schedule. Port-only polled combs cannot change between the
    // dispatches of one eval(), so they run once here, before the first
    // pass (which skips them, as does every SCC part).
    if (!oncePerEval.empty()) {
      os << "    // Eval-invariant work: port-only partitions.\n";
      for (Operation &op : top)
        if (oncePerEval.contains(&op))
          emitGuardedCombCall(cast<pyc::CombOp>(&op), combIndex.lookup(&op),
                              "    ", os, nt, opts.combStats);
    }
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
  };
  if (failed(emitEvalMethod("eval", /*withRelay=*/true)))
    return failure();
  // eval_state_only(): the parent calls this when it re-enters the child after
  // a clock edge and no input differs from the child's last eval(). Then the
  // port relay would copy identical values and wake nothing, while the ESSENT
  // dispatch must still run: the child's register commits marked every comb
  // that reads them, and those outputs may move. On a full-topology schedule
  // (emitEvalNode line) the relay combs are left out; on any other schedule the
  // method is textually a second eval(), which is correct, just not cheaper.
  if (isBoundaryChild) {
    os << "  // eval() minus the input-port relay; for the parent's state-only\n"
       << "  // re-entry (no input differs since the last eval()).\n";
    if (failed(emitEvalMethod("eval_state_only", /*withRelay=*/false)))
      return failure();
  }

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
        // Boundary-protocol instance: tag this as a state-only invalidation.
        // The helper still re-enters the child (its register commits woke
        // combs), but through eval_state_only() rather than a full eval().
        // A parallel parent's helper is not on the protocol (see
        // boundaryInst), so it neither sets nor reads the tag.
        if (instBoundary[i] && !parallelInstances &&
            usePackedInstanceEvalCache(instInfos[i]))
          os << "    " << instInfos[i].member << "_eval_cache_state_dirty = true;\n";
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

  if (opts.combStats && !combs.empty()) {
    os << "  // Diagnostic (--comb-stats): one line per fused comb, \"<idx> <real "
       << "evals> <wakes with no input change>\".  A high second number means "
       << "the partition is woken far more often than its inputs change.\n";
    os << "  void dumpCombStats() const {\n";
    os << "    std::cerr << \"PYC_COMBSTAT_PASSES " << structName
       << " \" << _pyc_comb_stat_passes << \"\\n\";\n";
    os << "    for (std::size_t i = 0; i < " << combs.size()
       << "; ++i)\n";
    os << "      std::cerr << \"PYC_COMBSTAT " << structName
       << " \" << i << \" \" "
       << "<< _pyc_comb_stat_evals[i] << \" \" "
       << "<< _pyc_comb_stat_wake_only[i] << \"\\n\";\n";
    os << "  }\n\n";
  }

	  os << "};\n\n";
	  return success();
	}

} // namespace

unsigned resolveCppParallelInstances(unsigned flag) {
  if (flag != 0)
    return flag;
  return std::min(std::max(1u, std::thread::hardware_concurrency()),
                  kMaxParallelInstances);
}

// ---------------------------------------------------------------------------
// placement attribute readers (used by emit + profile consumers)
// ---------------------------------------------------------------------------

std::optional<unsigned> getModuleCombChunkNodes(ModuleOp module) {
  auto attr = module->getAttrOfType<IntegerAttr>(kCppCombChunkNodesAttr);
  if (!attr)
    return std::nullopt;
  return static_cast<unsigned>(attr.getValue().getZExtValue());
}

static std::optional<uint64_t> readSummaryField(func::FuncOp f, StringRef key) {
  auto dict = f->getAttrOfType<DictionaryAttr>(kCppPlacementSummaryAttr);
  if (!dict)
    return std::nullopt;
  auto attr = dict.get(key);
  if (!attr)
    return std::nullopt;
  if (auto intAttr = dyn_cast<IntegerAttr>(attr))
    return intAttr.getValue().getZExtValue();
  return std::nullopt;
}

std::optional<CppPlacementSummary> getFuncPlacementSummary(func::FuncOp f) {
  auto structMembers = readSummaryField(f, "struct_members");
  if (!structMembers)
    return std::nullopt;
  CppPlacementSummary summary;
  summary.structMembers = static_cast<unsigned>(*structMembers);
  if (auto v = readSummaryField(f, "local_in_method"))
    summary.localInMethod = static_cast<unsigned>(*v);
  if (auto v = readSummaryField(f, "probe_pinned_struct"))
    summary.probePinnedStruct = static_cast<unsigned>(*v);
  if (auto v = readSummaryField(f, "cross_part_promoted"))
    summary.crossPartPromoted = static_cast<unsigned>(*v);
  if (auto v = readSummaryField(f, "scheduled_cross_method"))
    summary.scheduledCrossMethod = static_cast<unsigned>(*v);
  if (auto v = readSummaryField(f, "scheduled_cut_weight"))
    summary.scheduledCutWeight = *v;
  return summary;
}

CppStorageKind getValueCppStorage(Value v) {
  Operation *op = v.getDefiningOp();
  if (!op)
    return CppStorageKind::Struct;
  if (auto a = op->getAttrOfType<StringAttr>(kCppStorageAttr)) {
    if (a.getValue() == "local")
      return CppStorageKind::Local;
    if (a.getValue() == "alias")
      return CppStorageKind::Alias;
  }
  return CppStorageKind::Struct;
}

StringRef getValueCppOwner(Value v) {
  Operation *op = v.getDefiningOp();
  if (!op)
    return {};
  if (auto a = op->getAttrOfType<StringAttr>(kCppOwnerAttr))
    return a.getValue();
  return {};
}

// ---------------------------------------------------------------------------
// CppEmitterPlacementState (per-emission helpers used by emit code)
// ---------------------------------------------------------------------------

bool CppEmitterPlacementState::emitLocalDeclIfNeeded(Value v, Type ty, StringRef name,
                                                     llvm::raw_ostream &os, unsigned indentSpaces) {
  if (getValueCppStorage(v) != CppStorageKind::Local)
    return false;
  StringRef owner = getValueCppOwner(v);
  if (!owner.empty() && owner != currentMethod)
    return false;
  if (!declaredLocals.insert(v).second)
    return false;
  for (unsigned i = 0; i < indentSpaces; ++i)
    os << ' ';
  os << cppType(ty) << " " << name << "{};\n";
  return true;
}

void CppEmitterPlacementState::emitValueAssign(Value result, Type ty, StringRef name, StringRef expr,
                                               llvm::raw_ostream &os, unsigned indentSpaces) {
  for (unsigned i = 0; i < indentSpaces; ++i)
    os << ' ';

  // Struct members: plain assignment.
  if (getValueCppStorage(result) != CppStorageKind::Local) {
    os << name << " = " << expr << ";\n";
    return;
  }

  // Method-local Wire<>: declare-with-init on first assignment, plain assign on reuse.
  if (declaredLocals.insert(result).second)
    os << cppType(ty) << " " << name << " = " << expr << ";\n";
  else
    os << name << " = " << expr << ";\n";
}

LogicalResult emitCpp(ModuleOp module, llvm::raw_ostream &os, const CppEmitterOptions &opts) {
  if (failed(requireCombChunkConfig(module)))
    return failure();
  const CppEmitterOptions effectiveOpts = effectiveEmitOpts(module, opts);
  ObservationPlans probePlans;
  if (failed(loadObservationPlans(module, effectiveOpts.probePlanPath,
                                  /*traceCodegenPlanPath=*/"", probePlans)))
    return failure();

  os << "// pyCircuit C++ emission (prototype)\n";
  os << "#include <array>\n";
  os << "#include <cstdlib>\n";
  os << "#include <cstdint>\n";
  os << "#include <iostream>\n";
  os << "#include <memory>\n";
  os << "#include <string>\n";
  os << "#include <utility>\n";
  os << "#include <cpp/pyc_sim.hpp>\n";
  os << "#include <cpp/pyc_state_loop.hpp>\n";
  os << "#include <cpp/pyc_change_scheduler.hpp>\n";
  if (resolveCppParallelInstances(opts.parallelInstances) >= 2)
    os << "#include <cpp/pyc_parallel.hpp>\n";
  os << "\n";

  // User-provided class headers for external modules (docs/external-modules.md):
  // one include per distinct ext symbol, resolved via the build include dirs.
  {
    llvm::StringMap<char> extHeaders;
    for (auto f0 : module.getOps<func::FuncOp>()) {
      if (f0.isDeclaration())
        continue;
      f0.walk([&](pyc::InstanceOp inst) {
        auto calleeAttr = inst->getAttrOfType<FlatSymbolRefAttr>("callee");
        if (!calleeAttr)
          return;
        if (!module.lookupSymbol<pyc::ExtModuleOp>(calleeAttr.getValue()))
          return;
        std::string extName = sanitizeId(calleeAttr.getValue());
        if (extHeaders.try_emplace(extName).second)
          os << "#include \"" << extName << ".hpp\"\n";
      });
    }
    if (!extHeaders.empty())
      os << "\n";
  }

  os << "namespace pyc::gen {\n\n";

  // Emit structs in dependency order so submodule types are defined before use.
  llvm::SmallVector<func::FuncOp> funcs;
  for (auto f : module.getOps<func::FuncOp>())
    funcs.push_back(f);

  llvm::StringMap<unsigned> indexByName;
  for (auto [i, f] : llvm::enumerate(funcs))
    indexByName.try_emplace(f.getSymName(), static_cast<unsigned>(i));

  llvm::SmallVector<llvm::SmallVector<unsigned>> succ(funcs.size());
  llvm::SmallVector<unsigned> indeg(funcs.size(), 0);

  for (auto it : llvm::enumerate(funcs)) {
    unsigned callerIdx = static_cast<unsigned>(it.index());
    func::FuncOp f = it.value();
    f.walk([&](pyc::InstanceOp inst) {
      auto calleeAttr = inst->getAttrOfType<FlatSymbolRefAttr>("callee");
      if (!calleeAttr)
        return;
      auto it = indexByName.find(calleeAttr.getValue());
      if (it == indexByName.end())
        return;
      unsigned calleeIdx = it->second;
      succ[calleeIdx].push_back(callerIdx);
      indeg[callerIdx]++;
    });
  }

  // Kahn topological sort; tie-break by symbol name for determinism.
  auto cmp = [&](unsigned a, unsigned b) { return funcs[a].getSymName() > funcs[b].getSymName(); };
  std::vector<unsigned> heap;
  heap.reserve(funcs.size());
  for (unsigned i = 0; i < funcs.size(); ++i)
    if (indeg[i] == 0)
      heap.push_back(i);
  std::make_heap(heap.begin(), heap.end(), cmp);

  llvm::SmallVector<unsigned> order;
  order.reserve(funcs.size());
  while (!heap.empty()) {
    std::pop_heap(heap.begin(), heap.end(), cmp);
    unsigned n = heap.back();
    heap.pop_back();
    order.push_back(n);
    for (unsigned s : succ[n]) {
      if (--indeg[s] == 0) {
        heap.push_back(s);
        std::push_heap(heap.begin(), heap.end(), cmp);
      }
    }
  }

  if (order.size() != funcs.size())
    return module.emitError("C++ emitter: module instance graph has a cycle");

  for (unsigned idx : order) {
    if (failed(emitFunc(funcs[idx], os, effectiveOpts, probePlans)))
      return failure();
  }

  os << "} // namespace pyc::gen\n";
  return success();
}

LogicalResult emitCppFunc(ModuleOp module, func::FuncOp f, llvm::raw_ostream &os, const CppEmitterOptions &opts) {
  if (failed(requireCombChunkConfig(module)))
    return failure();
  ObservationPlans probePlans;
  if (failed(loadObservationPlans(module, opts.probePlanPath,
                                  /*traceCodegenPlanPath=*/"", probePlans)))
    return failure();
  return emitFunc(f, os, effectiveEmitOpts(module, opts), probePlans);
}

} // namespace pyc
