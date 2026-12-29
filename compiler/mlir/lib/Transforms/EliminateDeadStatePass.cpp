#include "pyc/Transforms/Passes.h"
#include "pyc/Transforms/StateOptimization.h"

#include "pyc/Dialect/PYC/PYCOps.h"

#include "mlir/Dialect/Arith/IR/Arith.h"
#include "mlir/Dialect/Func/IR/FuncOps.h"
#include "mlir/IR/IRMapping.h"
#include "mlir/Interfaces/SideEffectInterfaces.h"
#include "mlir/Pass/Pass.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallVector.h"

using namespace mlir;

namespace pyc {
namespace {

static bool isConstantFalse(Value value) {
  if (auto constant = value.getDefiningOp<pyc::ConstantOp>())
    return constant.getValueAttr().getValue().isZero();
  auto constant = value.getDefiningOp<arith::ConstantOp>();
  auto bits = constant ? dyn_cast<IntegerAttr>(constant.getValue())
                       : IntegerAttr();
  return bits && bits.getValue().isZero();
}

static bool shouldKeep(Operation *op) {
  if (auto r = dyn_cast<pyc::RegOp>(op))
    return stateHasExternalObservation(op, r.getQ());
  if (auto delay = dyn_cast<pyc::DelayLineOp>(op))
    return stateHasExternalObservation(op, delay.getQ());
  return hasExternalObservationIdentity(op);
}

static bool isObserved(Operation *op) {
  return hasExternalObservationIdentity(op) ||
         op->hasAttr("pyc.lazy_probe_wires") ||
         op->hasAttr(lazyProbeSlicesAttrName());
}

static bool isStateOp(Operation *op) {
  return isa<pyc::RegOp, pyc::DelayLineOp, pyc::DelayTapOp, pyc::FifoOp,
             pyc::AsyncFifoOp, pyc::CdcSyncOp>(op);
}

static bool isErasableOp(Operation *op) {
  if (op->hasTrait<OpTrait::IsTerminator>() || op->getNumRegions() != 0)
    return false;
  if (isa<pyc::WireOp, pyc::AssignOp>(op) || isStateOp(op))
    return true;
  if (isa<pyc::AsyncMemNMOp, pyc::SyncMemNMOp, pyc::InstanceOp, pyc::AssertOp>(op))
    return false;
  return isMemoryEffectFree(op);
}

struct Liveness {
  func::FuncOp func;
  DenseSet<Value> liveValues;
  DenseSet<Operation *> liveOps;
  SmallVector<Value> valueWork;
  SmallVector<Operation *> opWork;

  explicit Liveness(func::FuncOp f) : func(f) {}

  void markValue(Value v) {
    if (v && liveValues.insert(v).second)
      valueWork.push_back(v);
  }
  void markOp(Operation *op) {
    if (op && liveOps.insert(op).second)
      opWork.push_back(op);
  }
  void markOperands(Operation *op) {
    for (Value v : op->getOperands())
      markValue(v);
  }
  void markParentComb(Operation *op) {
    auto comb = op->getParentOfType<pyc::CombOp>();
    if (!comb)
      return;
    markOp(comb);
    for (Value r : comb.getResults())
      markValue(r);
  }
  void markObserved(Operation *op) {
    markOp(op);
    markOperands(op);
    for (Value r : op->getResults())
      markValue(r);
    markParentComb(op);
  }

  void seed() {
    func.walk([&](Operation *op) {
      if (op == func.getOperation())
        return;
      if (isa<pyc::YieldOp>(op))
        return;
      if (auto ret = dyn_cast<func::ReturnOp>(op)) {
        for (Value v : ret.getOperands())
          markValue(v);
        return;
      }
      if (isa<pyc::AssertOp>(op)) {
        markOp(op);
        markOperands(op);
        markParentComb(op);
        return;
      }
      if (isa<pyc::AsyncMemNMOp, pyc::SyncMemNMOp, pyc::InstanceOp>(op)) {
        markOp(op);
        markOperands(op);
        markParentComb(op);
        return;
      }
      if (isObserved(op) || shouldKeep(op)) {
        markObserved(op);
        return;
      }
      if (!isErasableOp(op) && !isa<pyc::CombOp>(op)) {
        markOp(op);
        markOperands(op);
        markParentComb(op);
      }
    });
  }

  void propagate() {
    while (!valueWork.empty() || !opWork.empty()) {
      while (!valueWork.empty()) {
        Value v = valueWork.pop_back_val();
        if (auto arg = dyn_cast<BlockArgument>(v)) {
          Block *owner = arg.getOwner();
          if (auto comb = dyn_cast_or_null<pyc::CombOp>(owner->getParentOp())) {
            unsigned idx = arg.getArgNumber();
            if (idx < comb.getNumOperands())
              markValue(comb.getOperand(idx));
          }
          continue;
        }
        auto res = cast<OpResult>(v);
        Operation *def = res.getOwner();
        if (auto comb = dyn_cast<pyc::CombOp>(def)) {
          markOp(comb);
          auto yield = dyn_cast_or_null<pyc::YieldOp>(
              comb.getBody().front().getTerminator());
          unsigned idx = res.getResultNumber();
          if (yield && idx < yield.getNumOperands())
            markValue(yield.getOperand(idx));
          continue;
        }
        markOp(def);
        if (isa<pyc::WireOp>(def)) {
          for (OpOperand &use : res.getUses()) {
            auto assign = dyn_cast<pyc::AssignOp>(use.getOwner());
            if (assign && use.getOperandNumber() == 0)
              markOp(assign);
          }
        }
      }
      while (!opWork.empty()) {
        Operation *op = opWork.pop_back_val();
        if (isa<pyc::CombOp>(op))
          continue;
        if (auto assign = dyn_cast<pyc::AssignOp>(op)) {
          if (assign.getNumOperands() > 1)
            markValue(assign.getOperand(1));
          continue;
        }
        markOperands(op);
      }
    }
  }
};

struct EliminateDeadStatePass : public PassWrapper<EliminateDeadStatePass, OperationPass<func::FuncOp>> {
  MLIR_DEFINE_EXPLICIT_INTERNAL_INLINE_TYPE_ID(EliminateDeadStatePass)

  StringRef getArgument() const override { return "pyc-eliminate-dead-state"; }
  StringRef getDescription() const override {
    return "Eliminate sequential state, dead comb results and logic cones "
           "without observable roots";
  }

  void runOnOperation() override { runEliminateDeadState(getOperation()); }
};

} // namespace

std::unique_ptr<::mlir::Pass> createEliminateDeadStatePass() { return std::make_unique<EliminateDeadStatePass>(); }

void runEliminateDeadState(func::FuncOp function) {
  bool changed = true;
  while (changed) {
    changed = false;
    llvm::SmallVector<Operation *, 16> toErase;

    Liveness liveness(function);
    liveness.seed();
    liveness.propagate();

    DenseSet<Operation *> replacedCombs;
    SmallVector<pyc::CombOp> combs;
    function.walk([&](pyc::CombOp comb) { combs.push_back(comb); });
    for (pyc::CombOp comb : combs) {
      if (!liveness.liveOps.contains(comb))
        continue;
      auto yield = dyn_cast_or_null<pyc::YieldOp>(
          comb.getBody().front().getTerminator());
      if (!yield)
        continue;
      SmallVector<unsigned> keptResults;
      for (unsigned i = 0; i < comb.getNumResults(); ++i)
        if (liveness.liveValues.contains(comb.getResult(i)))
          keptResults.push_back(i);
      if (keptResults.empty())
        continue;
      Block &oldBody = comb.getBody().front();
      SmallVector<unsigned> keptArgs;
      for (unsigned i = 0; i < oldBody.getNumArguments(); ++i)
        if (liveness.liveValues.contains(oldBody.getArgument(i)))
          keptArgs.push_back(i);
      bool needsRebuild = keptResults.size() != comb.getNumResults() ||
                          keptArgs.size() != oldBody.getNumArguments();
      for (Operation &op : oldBody.without_terminator())
        needsRebuild |= !liveness.liveOps.contains(&op);
      if (!needsRebuild)
        continue;

      SmallVector<Type> outTypes;
      for (unsigned i : keptResults)
        outTypes.push_back(comb.getResult(i).getType());
      SmallVector<Value> newInputs;
      for (unsigned i : keptArgs)
        newInputs.push_back(comb.getOperand(i));

      OpBuilder outer(comb.getOperation());
      auto newComb = outer.create<pyc::CombOp>(
          comb.getLoc(), outTypes, newInputs);
      newComb->setAttrs(comb->getAttrs());
      Block *newBody = new Block();
      newComb.getBody().push_back(newBody);
      for (Value in : newInputs)
        newBody->addArgument(in.getType(), newComb.getLoc());

      IRMapping mapping;
      for (auto [newIdx, oldIdx] : llvm::enumerate(keptArgs))
        mapping.map(oldBody.getArgument(oldIdx),
                    newComb.getBody().front().getArgument(newIdx));
      OpBuilder inner = OpBuilder::atBlockEnd(newBody);
      for (Operation &op : oldBody.without_terminator()) {
        if (!liveness.liveOps.contains(&op))
          continue;
        Operation *cloned = inner.clone(op, mapping);
        for (auto [oldRes, newRes] :
             llvm::zip_equal(op.getResults(), cloned->getResults()))
          mapping.map(oldRes, newRes);
      }
      SmallVector<Value> yieldVals;
      for (unsigned i : keptResults)
        yieldVals.push_back(mapping.lookupOrDefault(yield.getOperand(i)));
      inner.create<pyc::YieldOp>(newComb.getLoc(), yieldVals);

      DenseMap<int64_t, int64_t> resultMap;
      for (auto [newIdx, oldIdx] : llvm::enumerate(keptResults)) {
        resultMap[static_cast<int64_t>(oldIdx)] = static_cast<int64_t>(newIdx);
        comb.getResult(oldIdx).replaceAllUsesWith(newComb.getResult(newIdx));
      }
      if (auto lazy = comb->getAttrOfType<ArrayAttr>("pyc.lazy_probe_wires")) {
        SmallVector<Attribute> entries;
        for (Attribute entry : lazy) {
          auto dict = dyn_cast<DictionaryAttr>(entry);
          auto res = dict ? dict.getAs<IntegerAttr>("result") : IntegerAttr();
          if (!res || !resultMap.contains(res.getInt())) {
            entries.push_back(entry);
            continue;
          }
          NamedAttrList fields(dict);
          fields.set("result",
                     IntegerAttr::get(IntegerType::get(comb.getContext(), 64),
                                      resultMap[res.getInt()]));
          entries.push_back(DictionaryAttr::get(comb.getContext(), fields));
        }
        newComb->setAttr("pyc.lazy_probe_wires",
                         ArrayAttr::get(comb.getContext(), entries));
      }
      liveness.liveOps.insert(newComb.getOperation());
      replacedCombs.insert(comb.getOperation());
    }

    for (Block &block : function.getBody()) {
      for (Operation &op : block) {
        if (op.hasTrait<OpTrait::IsTerminator>())
          continue;
        if (isa<pyc::CombOp>(&op)) {
          if (replacedCombs.contains(&op) || !liveness.liveOps.contains(&op))
            toErase.push_back(&op);
          continue;
        }
        if (liveness.liveOps.contains(&op))
          continue;
        if (isObserved(&op) || shouldKeep(&op))
          continue;
        if (isErasableOp(&op))
          toErase.push_back(&op);
      }
    }

    auto isDeadMem = [&](Operation *mem, ValueRange rdatas, ValueRange wvalids) {
      if (mem->hasAttr("init"))
        return false;
      if (!llvm::all_of(rdatas, [](Value v) { return v.use_empty(); }))
        return false;
      return llvm::all_of(wvalids, isConstantFalse);
    };
    function.walk([&](Operation *op) {
      if (shouldKeep(op))
        return;
      if (auto mem = dyn_cast<pyc::AsyncMemNMOp>(op)) {
        if (isDeadMem(op, mem.getRdatas(), mem.getWvalids()))
          toErase.push_back(op);
        return;
      }
      if (auto mem = dyn_cast<pyc::SyncMemNMOp>(op)) {
        if (isDeadMem(op, mem.getRdatas(), mem.getWvalids()))
          toErase.push_back(op);
      }
    });

    if (toErase.empty())
      break;
    // Break self-updating cycles before erasing the whole dead set.
    for (Operation *op : toErase)
      op->dropAllUses();
    for (Operation *op : toErase)
      op->erase();
    changed = true;
  }
}

static PassRegistration<EliminateDeadStatePass> pass;

} // namespace pyc
