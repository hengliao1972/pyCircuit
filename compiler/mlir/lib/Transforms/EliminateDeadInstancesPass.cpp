#include "pyc/Transforms/Passes.h"

#include "pyc/Dialect/PYC/PYCOps.h"

#include "mlir/Dialect/Func/IR/FuncOps.h"
#include "mlir/IR/BuiltinOps.h"
#include "mlir/Pass/Pass.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallVector.h"

using namespace mlir;

namespace pyc {
namespace {

template <typename OpT>
static bool allResultsUnused(OpT op) {
  for (Value v : op->getResults()) {
    if (!v.use_empty())
      return false;
  }
  return true;
}

static bool shouldKeep(Operation *op) {
  if (auto keep = op->getAttrOfType<BoolAttr>("pyc.debug_keep"))
    return keep.getValue();
  return false;
}

struct EliminateDeadInstancesPass : public PassWrapper<EliminateDeadInstancesPass, OperationPass<ModuleOp>> {
  MLIR_DEFINE_EXPLICIT_INTERNAL_INLINE_TYPE_ID(EliminateDeadInstancesPass)

  StringRef getArgument() const override { return "pyc-eliminate-dead-instances"; }
  StringRef getDescription() const override {
    return "Eliminate dead pyc.instance ops unless explicitly kept for probe/debug registration";
  }

  // Module-level (serial): the callee analysis walks sibling functions, which
  // function passes cannot do under parallel pass execution.
  void runOnOperation() override {
    ModuleOp top = getOperation();

    // Callees that instantiate memory ops transitively hold persistent state,
    // so their instances survive even when all results are unused.
    llvm::DenseSet<llvm::StringRef> memCallees;
    llvm::DenseMap<llvm::StringRef, llvm::SmallVector<llvm::StringRef, 4>>
        callGraph;
    top->walk([&](func::FuncOp callee) {
      auto name = callee.getName();
      callee.walk([&](Operation *op) {
        if (isa<pyc::AsyncMemNMOp, pyc::SyncMemNMOp>(op))
          memCallees.insert(name);
        else if (auto inst = dyn_cast<pyc::InstanceOp>(op))
          if (auto calleeAttr =
                  inst->getAttrOfType<mlir::FlatSymbolRefAttr>("callee"))
            callGraph[name].push_back(calleeAttr.getValue());
        return WalkResult::advance();
      });
    });
    bool changed = true;
    while (changed) {
      changed = false;
      for (auto &[caller, callees] : callGraph) {
        if (memCallees.contains(caller))
          continue;
        if (llvm::any_of(callees, [&](llvm::StringRef callee) {
              return memCallees.contains(callee);
            })) {
          memCallees.insert(caller);
          changed = true;
        }
      }
    }

    for (auto f : top.getOps<func::FuncOp>()) {
      bool funcChanged = true;
      while (funcChanged) {
        funcChanged = false;
        llvm::SmallVector<Operation *> toErase;

        f.walk([&](pyc::InstanceOp inst) {
          if (shouldKeep(inst))
            return;
          auto calleeAttr =
              inst->getAttrOfType<mlir::FlatSymbolRefAttr>("callee");
          if (calleeAttr && memCallees.contains(calleeAttr.getValue()))
            return;
          if (allResultsUnused(inst))
            toErase.push_back(inst.getOperation());
        });

        if (toErase.empty())
          break;
        for (Operation *op : toErase)
          op->erase();
        funcChanged = true;
      }
    }
  }
};

} // namespace

std::unique_ptr<::mlir::Pass> createEliminateDeadInstancesPass() {
  return std::make_unique<EliminateDeadInstancesPass>();
}

static PassRegistration<EliminateDeadInstancesPass> pass;

} // namespace pyc
