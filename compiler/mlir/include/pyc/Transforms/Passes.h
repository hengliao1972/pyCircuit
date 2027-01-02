#pragma once

#include <memory>
#include <optional>
#include <string>

#include "mlir/Dialect/Func/IR/FuncOps.h"
#include "mlir/Pass/Pass.h"

#include "llvm/ADT/StringRef.h"

namespace pyc {

// Default ESSENT wake-set budget: the number of distinct state sources one
// partition may read. Override it with the essent-max-wake option.
inline constexpr unsigned kEssentDefaultMaxWake = 32;

std::unique_ptr<::mlir::Pass> createCombCanonicalizePass();
std::unique_ptr<::mlir::Pass> createSelectFoldPass();
std::unique_ptr<::mlir::Pass> createInlineFunctionsPass();
enum class FuseCombPartition { Signature, Gsim, Essent };

struct FuseCombGsimOptions {
  unsigned maxSupernodeSize = 32;
};

struct FuseCombEssentOptions {
  unsigned smallPartCutoff = 20;
  std::uint64_t maxCost = 0;
  unsigned maxWake = kEssentDefaultMaxWake;
  bool stats = false;
};

struct FuseCombOptions {
  FuseCombPartition partition = FuseCombPartition::Signature;
  FuseCombGsimOptions gsim;
  FuseCombEssentOptions essent;
};

llvm::StringRef fuseCombPartitionName(FuseCombPartition partition);
std::optional<FuseCombPartition> parseFuseCombPartition(llvm::StringRef name);

std::unique_ptr<::mlir::Pass>
createFuseCombPass(FuseCombOptions options = {});
std::unique_ptr<::mlir::Pass> createEliminateWiresPass();
std::unique_ptr<::mlir::Pass> createCombineDelayChainsPass();
std::unique_ptr<::mlir::Pass> createRetimePipelinesPass();
std::unique_ptr<::mlir::Pass> createPackI1RegsPass();
/// After C++ state opt remaps identities, drop pyc.name values that are not
/// in the runtime observation demand set (@probe source, trace fields, or
/// debug_keep/observable/probe*/trace*).
std::unique_ptr<::mlir::Pass>
createApplyObservationDemandPass(std::string probePlanPath = {},
                                 std::string traceCodegenPlanPath = {});
std::unique_ptr<::mlir::Pass> createLowerSCFToPYCStaticPass();
std::unique_ptr<::mlir::Pass> createCheckFrontendContractPass();
std::unique_ptr<::mlir::Pass> createCheckHierarchyDisciplinePass();
std::unique_ptr<::mlir::Pass> createCheckNoDynamicPass();
std::unique_ptr<::mlir::Pass> createCheckCombCyclesPass();
std::unique_ptr<::mlir::Pass> createCheckClockDomainsPass();
std::unique_ptr<::mlir::Pass> createChangeDrivenSchedulePass();
std::unique_ptr<::mlir::Pass> createCheckFlatTypesPass();
std::unique_ptr<::mlir::Pass> createPrunePortsPass();
std::unique_ptr<::mlir::Pass> createEliminateDeadStatePass();
std::unique_ptr<::mlir::Pass> createEliminateDeadInstancesPass();
std::unique_ptr<::mlir::Pass> createCheckLogicDepthPass(unsigned logicDepth);
std::unique_ptr<::mlir::Pass> createCollectCompileStatsPass();
std::unique_ptr<::mlir::Pass> createFlattenInstancesPass();
/// C++ emit prep: sets module comb chunk size and runs member placement.
/// C++ emit prep: sets module comb chunk size and runs member placement.
/// Named values stay on the struct so probes and VCD sampling keep stable
/// addresses. A trace codegen plan, when given, must name fields that exist.
std::unique_ptr<::mlir::Pass>
createCppPlacementPass(unsigned combChunkNodes = 0,
                       std::string traceCodegenPlanPath = {});

/// Phase runners shared with the unified StateOptimizePass. Defined next to
/// the passes whose cores they drive.
void runRetimePipelines(::mlir::func::FuncOp function);
/// Merge parallel register copies (same data, clock/reset/enable/init) into
/// a single register.
std::unique_ptr<::mlir::Pass> createMergeRegCopiesPass();
void runDelayChainFormAndShare(::mlir::func::FuncOp function);
void runEliminateDeadState(::mlir::func::FuncOp function);

/// Unified C++-only structural state optimization pipeline: one func-level
/// pass that runs the state rewrites in a fixed order.
std::unique_ptr<::mlir::Pass> createStateOptimizePass();

/// Analysis-only: tag each pyc.reg / scalar pyc.delay_line with
/// `pyc.loop_id` (one loop per equivalent clock domain) plus function-level
/// stats; the C++ emitter lowers each loop into one pyc::cpp::RegLoop /
/// DelayLoop update loop.
std::unique_ptr<::mlir::Pass> createStateLoopPartitionPass();

} // namespace pyc
