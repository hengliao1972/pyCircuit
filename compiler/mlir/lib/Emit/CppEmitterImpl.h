// Private declarations shared by the CppEmitter*.cpp files.
#pragma once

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

namespace pyc {
namespace cpp_emit {

// Above this many sibling instances the per-instance switch body of the fork
// group costs more I-cache than the fork saves, so the serial chunked emission
// is kept instead.
static constexpr unsigned kMaxParallelInstances = 32;
inline const llvm::DenseMap<int64_t, llvm::SmallVector<pyc::DelayLineOp>>
    kEmptyDelayLoops{};
// Helpers without emitter types in their signatures (used by the types below).
bool argumentIsClockOnly(mlir::func::FuncOp func, unsigned argIdx,
                         mlir::ModuleOp module,
                         llvm::DenseMap<std::pair<mlir::Operation *, unsigned>, bool> &memo);
std::string regLoopName(int64_t loopId);
std::string sanitizeId(llvm::StringRef s);
std::string cppStringLiteral(llvm::StringRef s);
std::string cppType(mlir::Type ty);
unsigned bitWidth(mlir::Type ty);
unsigned planeWords(mlir::Type ty);
std::string firstLeafData(mlir::Type ty, const std::string &name);
std::size_t packedWireWordCount(mlir::Type ty);
void emitWireProbes(llvm::raw_ostream &os, mlir::Type ty, unsigned w,
                    const std::string &fieldPath, const std::string &cppExpr);
std::string getPortName(mlir::func::FuncOp f, unsigned idx, bool isResult);
std::string getPortCanonicalFieldPath(mlir::func::FuncOp f, unsigned idx, bool isResult);
void computeUniquePortNames(mlir::func::FuncOp f,
                            std::vector<std::string> &inNames,
                            std::vector<std::string> &outNames);
void computeUniqueExtPortNames(pyc::ExtModuleOp ext,
                               std::vector<std::string> &inNames,
                               std::vector<std::string> &outNames);
bool isDirtyDrivenInput(mlir::Value input);
void emitCombRunDispatch(llvm::ArrayRef<unsigned> combIndices,
                          llvm::StringRef indent, llvm::raw_ostream &os,
                          llvm::ArrayRef<unsigned> primIndices = {});
bool hasDirtyPolledBoundaryInput(pyc::CombOp comb);
mlir::BlockArgument getPortArgument(mlir::Value input);
bool isCombPolledInput(mlir::Value input);
bool isPlainEmittedName(llvm::StringRef name);

struct NameTable {
  llvm::DenseMap<mlir::Value, std::string> names;
  llvm::StringMap<unsigned> used;
  int next = 0;

  std::string unique(std::string base) {
    unsigned &n = used[base];
    n++;
    if (n == 1)
      return base;
    return base + "_" + std::to_string(n);
  }

  std::string get(mlir::Value v) {
    if (auto it = names.find(v); it != names.end())
      return it->second;
    if (mlir::Value target = getValueCppAliasTarget(v)) {
      std::string n = get(target);
      names.try_emplace(v, n);
      return n;
    }
    if (mlir::Operation *def = v.getDefiningOp()) {
      if (auto nAttr = def->getAttrOfType<mlir::StringAttr>("pyc.name")) {
        auto lazy = def->getAttrOfType<mlir::BoolAttr>("pyc.observe_lazy");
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
  mlir::Operation *operation = nullptr;
  unsigned resultIndex = 0;
  uint64_t id = 0;
  uint64_t rank = 0;
  uint64_t slot = 0;
  llvm::SmallVector<uint64_t> fanout;
};

struct EmissionSchedule {
  llvm::SmallVector<EmissionScheduleNode> nodes;
  llvm::DenseMap<mlir::Value, unsigned> valueToNode;
};

struct ProbeAliasEntry {
  std::string canonicalPath;
  std::string sourcePath;
};

enum class SeqStateKind : std::uint8_t {
  Unknown = 0,
  Visiting = 1,
  NoSequential = 2,
  HasSequential = 3,
};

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

// Helpers shared across the emitter files.
mlir::FailureOr<EmissionSchedule> readEmissionSchedule(mlir::func::FuncOp func);
bool functionHasSequentialState(mlir::func::FuncOp f, mlir::ModuleOp mod,
                                llvm::DenseMap<mlir::Operation *, SeqStateKind> &memo);
std::string delayTapReadExpr(pyc::DelayLineOp delay, unsigned depth,
                             NameTable &nt,
                             const llvm::DenseMap<int64_t, llvm::SmallVector<pyc::DelayLineOp>> &delayLoopLines);
mlir::LogicalResult emitCombAssign(mlir::Operation &op, llvm::raw_ostream &os,
                                   NameTable &nt,
                                   CppEmitterPlacementState *ps = nullptr,
                                   const llvm::DenseMap<int64_t, llvm::SmallVector<pyc::DelayLineOp>> *delayLoopLines = nullptr,
                                   llvm::StringRef structName = llvm::StringRef());
void collectFanoutWordMasks(mlir::Value value, const EmissionSchedule &schedule,
                            const llvm::DenseMap<mlir::Operation *, unsigned> &combIndices,
                            llvm::SmallVectorImpl<std::pair<unsigned, uint64_t>> &out);
void emitMetadataCombFanout(mlir::Value value, llvm::raw_ostream &os,
                            const EmissionSchedule &schedule,
                            const llvm::DenseMap<mlir::Operation *, unsigned> &combIndices,
                            NameTable &nt, llvm::StringRef indent = "      ",
                            bool deferredWake = false,
                            llvm::StringRef guard = {});
bool hasMetadataCombFanout(mlir::Value value, const EmissionSchedule &schedule,
                           const llvm::DenseMap<mlir::Operation *, unsigned> &combIndices);
void emitGuardedMetadataCombFanout(llvm::StringRef condition, mlir::Value value,
                                   llvm::raw_ostream &os,
                                   const EmissionSchedule &schedule,
                                   const llvm::DenseMap<mlir::Operation *, unsigned> &combIndices,
                                   NameTable &nt, llvm::StringRef indent,
                                   bool deferredWake = false,
                                   llvm::StringRef guard = {});
void emitGuardedCombCall(pyc::CombOp comb, unsigned idx, llvm::StringRef indent,
                         llvm::raw_ostream &os, NameTable &nt);
mlir::LogicalResult emitCombMethod(pyc::CombOp comb, llvm::raw_ostream &os,
                                   NameTable &nt, unsigned idx,
                                   const CppEmitterOptions &opts,
                                   const EmissionSchedule &schedule,
                                   const llvm::DenseMap<mlir::Operation *, unsigned> &combIndices,
                                   const llvm::DenseMap<int64_t, llvm::SmallVector<pyc::DelayLineOp>> *delayLoopLines = nullptr,
                                   const LaneMarkTable *laneMarks = nullptr,
                                   llvm::StringRef structName = llvm::StringRef());

struct InstInfo {
  pyc::InstanceOp op;
  mlir::func::FuncOp callee;
  pyc::ExtModuleOp ext;
  std::string member;
  std::string seg;
  std::string childType;
  std::vector<std::string> inPorts;
  std::vector<std::string> outPorts;
  std::vector<char> clockOnlyIn;
};

// One module function's C++ struct. The phase methods append to the struct in
// the order used by run(); each continues where the previous one stopped.
class CppFuncEmitter {
public:
  CppFuncEmitter(mlir::func::FuncOp func, llvm::raw_ostream &stream,
                 const CppEmitterOptions &options, const ObservationPlans &plans);

  mlir::LogicalResult run();

  mlir::LogicalResult emitHeaderAndPorts();
  mlir::LogicalResult analyzeStateLoops();
  mlir::LogicalResult analyzeEvalGateAndInstances();
  mlir::LogicalResult emitMembers();
  mlir::LogicalResult emitBindings();
  mlir::LogicalResult emitConstructor();
  mlir::LogicalResult buildLaneMarkTable();
  mlir::LogicalResult emitEvalCombPass();
  mlir::LogicalResult planParallelStages();
  mlir::LogicalResult emitInstanceHelpers();
  mlir::LogicalResult emitEval();
  mlir::LogicalResult emitTick();

  // Topological order over the IR ops (optionally including the primitives
  // evaluated during eval()); false when the op graph has a cycle.
  bool topoOrderOps(bool includePrims,
                    llvm::SmallVector<mlir::Operation *> &ordered);
  // Assign dirty bits to the eval primitives (instance/fifo/async_fifo/
  // async_mem) so the no-topo path can trigger them from the dirty set like
  // combs; must run after the combs have their indices.
  void assignInlinePrimDirtyBits();
  // Dirty-bit triggered evaluation of one eval primitive, emitted inline in
  // eval_comb_pass() at the primitive's schedule position.
  void emitPrimDirtyEval(mlir::Operation *op, llvm::StringRef indent);
  // Boundary inputs (no dirty bit, can change: module inputs) of one eval
  // primitive, as (snapshot position, value); constants are left out.
  llvm::SmallVector<std::pair<unsigned, mlir::Value>> primBoundaryInputs(
      const llvm::SmallVector<std::pair<unsigned, mlir::Value>> &inputs);
  // Body of eval_prim_<k>() for one eval primitive (take, snapshots, eval,
  // output wake); emitted once per primitive ahead of eval_comb_pass().
  void emitPrimEvalBody(
      mlir::Operation *op, unsigned k,
      llvm::ArrayRef<std::pair<unsigned, mlir::Value>> boundary,
      llvm::StringRef body);
  // Inputs an eval primitive reads combinationally, as (position, value) in
  // one stable order shared by the snapshot declaration and the guard.
  llvm::SmallVector<std::pair<unsigned, mlir::Value>> primEvalInputs(
      mlir::Operation *op);

  // Bindings shared by the member, constructor and tick emission.
  std::tuple<std::string, std::string, std::string> delayBinding(pyc::DelayLineOp delay);
  std::pair<std::string, std::string> probePendingNext(pyc::RegOp r);
  std::uint64_t scheduleSlot(mlir::Operation *op);
  template <typename T> void sortBySchedule(T &operations);
  unsigned instancePackedCacheWordCount(const InstInfo &ii);
  bool usePackedInstanceEvalCache(const InstInfo &ii);
  bool isClockedExt(const InstInfo &ii);
  void emitInstanceEvalWithCache(const InstInfo &ii, llvm::StringRef indent,
                                 llvm::StringRef changedAnyVar = llvm::StringRef());
  void emitPrimitiveOutputSnapshots(llvm::ArrayRef<mlir::Value> outputs, llvm::StringRef indent,
                                    llvm::StringRef prefix);
  void emitPrimitiveOutputWake(llvm::ArrayRef<mlir::Value> outputs, llvm::StringRef indent,
                               llvm::StringRef prefix);
  void emitFifoEvalWithCache(pyc::FifoOp fifo, llvm::StringRef indent,
                             llvm::StringRef changedAnyVar = llvm::StringRef());
  void emitAsyncFifoEvalWithCache(pyc::AsyncFifoOp fifo, llvm::StringRef indent,
                                  llvm::StringRef changedAnyVar = llvm::StringRef());
  void emitAsyncMemEvalWithCache(pyc::AsyncMemNMOp mem, llvm::StringRef indent,
                                 llvm::StringRef changedAnyVar = llvm::StringRef());

private:
  mlir::func::FuncOp f;
  llvm::raw_ostream &os;
  const CppEmitterOptions &opts;
  const ObservationPlans &probePlans;
  NameTable nt;
  mlir::FailureOr<EmissionSchedule> schedule;
  mlir::Block &top;

  std::string structName;
  std::vector<std::string> inNames;
  std::vector<std::string> inCanon;
  std::vector<std::string> outNames;
  std::vector<std::string> outCanon;
  // Sequential primitive instances (collect stage).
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
  llvm::DenseSet<mlir::Value> stateOutputs;
  llvm::DenseMap<int64_t, llvm::SmallVector<pyc::RegOp>> regLoopRegs;
  llvm::SmallVector<int64_t> regLoopIds;
  llvm::SmallVector<int64_t> phasedRegLoopIds;
  llvm::SmallVector<int64_t> fusedRegLoopIds;
  llvm::DenseMap<int64_t, llvm::SmallVector<pyc::DelayLineOp>> delayLoopLines;
  llvm::SmallVector<int64_t> delayLoopIds;
  llvm::SmallVector<mlir::Value, 4> loopResetSignals;
  llvm::DenseMap<int64_t, unsigned> phasedReset, delayReset, fusedReset;
  llvm::SmallVector<unsigned, 4> fusedResetSignals;
  // NM names, filled post-sort.
  llvm::DenseMap<mlir::Operation *, std::string> syncMemNMInstName;
  // combIndex doubles as the dirty-bit index table: combs own
  // [0, combs.size()), and on the no-topo path the eval primitives own the
  // bits after the first 64-bit boundary past the combs (so no dirty word mixes
  // comb and primitive bits).
  llvm::DenseMap<mlir::Operation *, unsigned> combIndex;
  unsigned dirtyBits = 0;
  bool primsInline = false;
  llvm::SmallVector<mlir::Operation *, 16> inlinePrims;
  bool evalGateOn = false;
  // Input ports read by combs: the port snapshot and, per dirty word, the
  // combs to mark when the port changes.
  struct PortScan {
    unsigned argIndex;
    llvm::SmallVector<std::pair<unsigned, std::uint64_t>> words;
  };
  llvm::SmallVector<PortScan> portScans;
  llvm::SmallVector<unsigned> evalGateArgs;
  std::vector<InstInfo> instInfos;
  llvm::DenseMap<mlir::Operation *, unsigned> instIndex;
  std::vector<bool> instHasSequentialCallee;
  llvm::DenseMap<mlir::Operation *, std::string> asyncMemNMInstName;
  // Medium fanout glue modules still explode into large TUs if they keep the
  // per-port versioned cache form. Prefer the exact packed-word cache once an
  // instance reaches moderate input width/count.
  static constexpr unsigned kPackedInstanceCacheOperandThreshold = 12;
  static constexpr unsigned kPackedInstanceCacheWordThreshold = 16;
  bool fastEdge = false;
  bool hasPrimitiveBindings = false;
  LaneMarkTable laneMarkTable;
  std::size_t pendingWords = 0;
  bool visitEvery = false;
  llvm::SmallVector<std::string> instanceEvalHelperNames;
  llvm::SmallVector<mlir::Operation *> fullOrdered;
  bool hasFullTopo = false;
  bool parallelInstances = false;
  unsigned parallelThreads = 0;
  unsigned wakeWords = 0;
  llvm::DenseMap<mlir::Operation *, unsigned> opStage;
  unsigned parallelStageCount = 0;
};

} // namespace cpp_emit
} // namespace pyc
