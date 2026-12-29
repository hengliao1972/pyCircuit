//===- SelectFoldPass.cpp - Fold mux spines into select ops ---------------===//
//
// Collapses mux spines (nested pyc.mux along the false edge) into
// pyc.indexed_select when every sel is eq(one shared index, distinct
// ascending-consecutive constant keys), or into pyc.prio_select (first
// high condition wins, operand order is priority) otherwise.
//
//===----------------------------------------------------------------------===//

#include "pyc/Transforms/Passes.h"
#include "pyc/Transforms/StateOptimization.h"

#include "pyc/Dialect/PYC/PYCOps.h"

#include "mlir/Analysis/DataFlow/ConstantPropagationAnalysis.h"
#include "mlir/Analysis/DataFlow/DeadCodeAnalysis.h"
#include "mlir/Dialect/Arith/IR/Arith.h"
#include "mlir/Dialect/Func/IR/FuncOps.h"
#include "mlir/IR/PatternMatch.h"
#include "mlir/Pass/Pass.h"
#include "mlir/Interfaces/SideEffectInterfaces.h"
#include "llvm/ADT/STLExtras.h"

using namespace mlir;

namespace pyc {
namespace {

// Follow pyc.alias renames only; region-local values keep the fold inside the
// enclosing comb region (crossing comb inputs would break region isolation).
static Value resolveIndex(Value v, unsigned depth = 0) {
  if (!v || depth > 8)
    return {};
  if (auto a = v.getDefiningOp<pyc::AliasOp>())
    return resolveIndex(a.getIn(), depth + 1);
  return v;
}

static std::optional<uint64_t> constKey(Value v) {
  if (auto c = v.getDefiningOp<pyc::ConstantOp>()) {
    llvm::APInt bits = c.getValueAttr().getValue();
    if (bits.getBitWidth() <= 64)
      return bits.getZExtValue();
    return std::nullopt;
  }
  if (auto c = v.getDefiningOp<arith::ConstantOp>())
    if (auto i = dyn_cast<IntegerAttr>(c.getValue()))
      if (i.getValue().getBitWidth() <= 64)
        return i.getValue().getZExtValue();
  return std::nullopt;
}

static bool isObserved(Operation *op) {
  return hasExternalObservationIdentity(op) ||
         op->hasAttr("pyc.lazy_probe_wires") ||
         op->hasAttr(lazyProbeSlicesAttrName());
}

// Folds constant indices/fallback-equal arms and duplicate or constant
// priority conditions so unselected arms become dead.
static bool simplifyShortedSelect(Operation *op, IRRewriter &b) {
  if (isObserved(op))
    return false;
  if (auto indexed = dyn_cast<pyc::IndexedSelectOp>(op)) {
    if (auto idx = constKey(indexed.getIndex())) {
      uint64_t lo = static_cast<uint64_t>(indexed.getLo());
      uint64_t n = indexed.getArms().size();
      uint64_t rel = *idx - lo;
      Value picked =
          rel < n ? indexed.getArms()[rel] : indexed.getDefaultValue();
      indexed.getResult().replaceAllUsesWith(picked);
      b.eraseOp(indexed);
      return true;
    }
    if (!indexed.getArms().empty() &&
        llvm::all_of(indexed.getArms(), [&](Value arm) {
          return arm == indexed.getDefaultValue();
        })) {
      indexed.getResult().replaceAllUsesWith(indexed.getDefaultValue());
      b.eraseOp(indexed);
      return true;
    }
    return false;
  }
  auto prio = dyn_cast<pyc::PrioSelectOp>(op);
  if (!prio)
    return false;
  Value fallback = prio.getDefaultValue();
  SmallVector<Value> conds, vals;
  DenseSet<Value> seenConds;
  bool changed = false;
  bool wholeValue = false;
  Value picked;
  for (auto [cond, val] : llvm::zip(prio.getConds(), prio.getVals())) {
    if (!seenConds.insert(cond).second) {
      changed = true;
      continue;
    }
    if (auto c = constKey(cond)) {
      if (*c == 0) {
        changed = true;
        continue;
      }
      fallback = val;
      changed = true;
      if (conds.empty()) {
        wholeValue = true;
        picked = val;
      }
      break;
    }
    conds.push_back(cond);
    vals.push_back(val);
  }
  while (!wholeValue && !conds.empty() && vals.back() == fallback) {
    conds.pop_back();
    vals.pop_back();
    changed = true;
  }
  if (wholeValue) {
    prio.getResult().replaceAllUsesWith(picked);
    b.eraseOp(prio);
    return true;
  }
  if (!changed)
    return false;
  if (conds.empty()) {
    prio.getResult().replaceAllUsesWith(fallback);
    b.eraseOp(prio);
    return true;
  }
  b.setInsertionPoint(prio);
  if (conds.size() == 1) {
    auto mux = b.create<pyc::MuxOp>(prio.getLoc(), prio.getType(),
                                    conds.front(), vals.front(), fallback);
    mux->setAttrs(prio->getAttrs());
    prio.getResult().replaceAllUsesWith(mux.getResult());
    b.eraseOp(prio);
    return true;
  }
  auto next = b.create<pyc::PrioSelectOp>(
      prio.getLoc(), prio.getType(), fallback, conds, vals);
  next->setAttrs(prio->getAttrs());
  prio.getResult().replaceAllUsesWith(next.getResult());
  b.eraseOp(prio);
  return true;
}

// One mux spine collected outermost-first. A step whose false edge does not
// continue into a live mux chain but whose true edge does is recorded with
// flip=true: the condition is negated and the arms swap, so the walk always
// continues on the effective false edge.
struct SpineStep {
  pyc::MuxOp mux;
  bool flip;
};
struct Spine {
  SmallVector<SpineStep> steps;
  Value base;
};

static bool collectSpine(pyc::MuxOp root, Spine &spine,
                         DenseSet<Operation *> &folded) {
  pyc::MuxOp cur = root;
  DenseSet<Operation *> seen;
  while (cur && !folded.count(cur) && seen.insert(cur).second) {
    if (!cur.getSel().getType().isInteger(1))
      return false;
    // Alias results are transparent renames; mux chains in module-port
    // wrappers are routinely cut by them.
    Value bNext = resolveIndex(cur.getB());
    Operation *bDef = bNext.getDefiningOp();
    auto bMux = bDef ? dyn_cast<pyc::MuxOp>(bDef) : pyc::MuxOp();
    pyc::MuxOp next;
    bool flip = false;
    if (bMux && !folded.count(bMux)) {
      next = bMux;
    } else {
      Value aNext = resolveIndex(cur.getA());
      Operation *aDef = aNext.getDefiningOp();
      auto aMux = aDef ? dyn_cast<pyc::MuxOp>(aDef) : pyc::MuxOp();
      if (aMux && !folded.count(aMux)) {
        next = aMux;
        flip = true;
      } else {
        spine.steps.push_back({cur, false});
        spine.base = bNext;
        return spine.steps.size() >= 2;
      }
    }
    spine.steps.push_back({cur, flip});
    cur = next;
  }
  return false;
}

// True when every sel is eq(shared index, constant key) and the keys step
// down by one from the outermost to the innermost mux. Sets lo to the
// innermost (smallest) key. The index must be at most 64 bits wide so emitters
// can compute the key from one word.
static bool matchIndexKeys(const Spine &spine, Value &index, uint64_t &lo) {
  index = {};
  lo = 0;
  SmallVector<uint64_t> keys;
  for (SpineStep st : spine.steps) {
    if (st.flip)
      return false;
    auto eq = st.mux.getSel().getDefiningOp<pyc::EqOp>();
    if (!eq)
      return false;
    std::optional<uint64_t> key = constKey(eq.getRhs());
    Value side = key ? resolveIndex(eq.getLhs()) : Value();
    if (!key) {
      key = constKey(eq.getLhs());
      side = key ? resolveIndex(eq.getRhs()) : Value();
    }
    if (!key || !side || (index && side != index))
      return false;
    index = side;
    keys.push_back(*key);
  }
  if (!index || cast<IntegerType>(index.getType()).getWidth() > 64)
    return false;
  lo = keys.back();
  for (unsigned i = 1; i < keys.size(); ++i)
    if (keys[i] + i != keys[0])
      return false;
  return true;
}

// One select covering steps (outermost first) over base. The false-edge order
// of a spine is the priority order; the ascending key suffix is the indexed
// form.
static Operation *buildSelect(OpBuilder &b, pyc::MuxOp at,
                              ArrayRef<SpineStep> steps, Value base,
                              Value index, uint64_t lo, bool table) {
  if (table) {
    SmallVector<Value> arms;
    for (SpineStep st : llvm::reverse(steps))
      arms.push_back(st.mux.getA());
    return b.create<pyc::IndexedSelectOp>(
        at.getLoc(), at.getType(), index, base, arms,
        b.getI64IntegerAttr(static_cast<int64_t>(lo)));
  }
  SmallVector<Value> conds, vals;
  for (SpineStep st : steps) {
    Value cond = st.mux.getSel();
    if (st.flip) {
      cond = b.create<pyc::NotOp>(at.getLoc(), cond.getType(), cond);
      vals.push_back(st.mux.getB());
    } else {
      vals.push_back(st.mux.getA());
    }
    conds.push_back(cond);
  }
  return b.create<pyc::PrioSelectOp>(at.getLoc(), at.getType(), base, conds,
                                     vals);
}

using ConstantLattice = dataflow::Lattice<dataflow::ConstantValue>;

struct StateConstants : dataflow::SparseConstantPropagation {
  using SparseConstantPropagation::SparseConstantPropagation;

  void visitOperation(Operation *op, ArrayRef<const ConstantLattice *> operands,
                      ArrayRef<ConstantLattice *> results) override {
    if (isa<pyc::RegOp, pyc::DelayLineOp>(op)) {
      auto powerUp = IntegerAttr::get(op->getResult(0).getType(), 0);
      propagateIfChanged(results[0], results[0]->join(dataflow::ConstantValue(
                                         powerUp, op->getDialect())));
      for (const ConstantLattice *data : operands.take_back(2))
        join(results[0], *data);
    } else if (isa<pyc::DelayTapOp>(op)) {
      join(results[0], *operands[0]);
    } else if (isa<pyc::WireOp>(op)) {
      if (llvm::none_of(op->getUsers(), llvm::IsaPred<pyc::AssignOp>))
        setAllToEntryStates(results);
      for (Operation *user : op->getUsers())
        if (auto assign = dyn_cast<pyc::AssignOp>(user))
          join(results[0], *getLatticeElementFor(op, assign.getSrc()));
    } else if (!isMemoryEffectFree(op)) {
      setAllToEntryStates(results);
    } else {
      for (Value operand : op->getOperands())
        if (Operation *source = operand.getDefiningOp())
          for (Value input : source->getOperands())
            getLatticeElementFor(op, input);
      SparseConstantPropagation::visitOperation(op, operands, results);
    }
  }
};

static void foldConstantState(func::FuncOp function) {
  DataFlowSolver solver;
  solver.load<dataflow::DeadCodeAnalysis>();
  solver.load<StateConstants>();
  if (failed(solver.initializeAndRun(function)))
    return;
  SmallVector<std::pair<Value, IntegerAttr>> constants;
  WalkResult solved = function.walk([&](Operation *op) {
    for (Value result : op->getResults()) {
      auto *state = solver.lookupState<ConstantLattice>(result);
      if (!state || state->getValue().isUninitialized())
        return WalkResult::interrupt();
      Attribute value = state->getValue().getConstantValue();
      if (value && !op->hasTrait<OpTrait::ConstantLike>())
        constants.emplace_back(result, cast<IntegerAttr>(value));
    }
    return WalkResult::advance();
  });
  if (solved.wasInterrupted())
    return;
  for (auto [value, constant] : constants) {
    OpBuilder builder(value.getDefiningOp());
    value.replaceUsesWithIf(
        builder.create<pyc::ConstantOp>(value.getLoc(), value.getType(),
                                        constant),
        [](OpOperand &use) {
          return !isa<pyc::AliasOp, pyc::AssignOp, pyc::CombOp, pyc::DelayTapOp,
                      pyc::ExtractOp, func::ReturnOp>(use.getOwner());
        });
  }
}

class SelectFoldPass
    : public PassWrapper<SelectFoldPass, OperationPass<func::FuncOp>> {
public:
  MLIR_DEFINE_EXPLICIT_INTERNAL_INLINE_TYPE_ID(SelectFoldPass)

  StringRef getArgument() const override { return "pyc-select-fold"; }
  StringRef getDescription() const override {
    return "Fold mux spines into pyc.indexed_select / pyc.prio_select, then "
           "fold state that powers up to zero and never changes";
  }

  void runOnOperation() override {
    func::FuncOp f = getOperation();
    IRRewriter b(f.getContext());
    DenseSet<Operation *> folded;
    SmallVector<Operation *, 16> roots;
    f->walk([&](Operation *op) {
      if (isa<pyc::MuxOp>(op))
        roots.push_back(op);
    });

    // Roots are visited outermost-first; folded muxes are erased and must not
    // be dereferenced again, so every erased op is kept in folded and checked
    // by pointer before any use. RAUW keeps live users consistent, so each
    // fold retires immediately and later spines see updated IR.
    SmallVector<Operation *> tableEqs;
    DenseSet<Operation *> deadEqs;
    for (Operation *op : llvm::reverse(roots)) {
      if (folded.count(op))
        continue;
      Spine spine;
      if (!collectSpine(cast<pyc::MuxOp>(op), spine, folded))
        continue;
      Value index;
      uint64_t lo = 0;
      bool table = matchIndexKeys(spine, index, lo);
      // Cut the spine at every step that has a user besides its spine parent;
      // each segment selects over the segment inside it, so shared suffixes
      // stay shared.
      size_t n = spine.steps.size();
      SmallVector<size_t> cuts{0};
      for (size_t i = 1; i < n; ++i) {
        Value step = spine.steps[i].mux.getResult();
        if (!step.hasOneUse() || *step.user_begin() != spine.steps[i - 1].mux)
          cuts.push_back(i);
      }
      Value inner = spine.base;
      SmallVector<pyc::MuxOp, 8> replaced;
      for (size_t k = cuts.size(); k-- > 0;) {
        size_t s = cuts[k];
        size_t e = k + 1 < cuts.size() ? cuts[k + 1] : n;
        pyc::MuxOp head = spine.steps[s].mux;
        // A one-step segment is a plain two-way mux; leave it in place.
        if (e - s == 1) {
          inner = head.getResult();
          continue;
        }
        for (size_t i = s; i < e; ++i)
          replaced.push_back(spine.steps[i].mux);
        b.setInsertionPoint(head);
        Operation *repl = buildSelect(
            b, head, ArrayRef<SpineStep>(spine.steps).slice(s, e - s), inner,
            index, lo + (n - e), table);
        head.getResult().replaceAllUsesWith(repl->getResult(0));
        inner = repl->getResult(0);
      }
      for (pyc::MuxOp m : replaced) {
        folded.insert(m);
        if (table)
          tableEqs.push_back(m.getSel().getDefiningOp());
        b.eraseOp(m);
      }
    }
    for (Operation *d : tableEqs) {
      if (!d || deadEqs.count(d))
        continue;
      if (d->use_empty()) {
        deadEqs.insert(d);
        b.eraseOp(d);
      }
    }

    bool simplified = true;
    while (simplified) {
      simplified = false;
      SmallVector<Operation *, 16> selects;
      f.walk([&](Operation *op) {
        if (isa<pyc::PrioSelectOp, pyc::IndexedSelectOp>(op))
          selects.push_back(op);
      });
      for (Operation *op : selects)
        simplified |= simplifyShortedSelect(op, b);
    }
    foldConstantState(f);
  }
};

} // namespace

std::unique_ptr<::mlir::Pass> createSelectFoldPass() {
  return std::make_unique<SelectFoldPass>();
}

static PassRegistration<SelectFoldPass> pass;

} // namespace pyc
