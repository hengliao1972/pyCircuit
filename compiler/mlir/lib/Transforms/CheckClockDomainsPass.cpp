#include "pyc/Transforms/Passes.h"
#include "pyc/Transforms/CombDepGraph.h"

#include "pyc/Dialect/PYC/PYCOps.h"
#include "pyc/Dialect/PYC/PYCTypes.h"

#include "mlir/Dialect/Arith/IR/Arith.h"
#include "mlir/Dialect/Func/IR/FuncOps.h"
#include "mlir/IR/BuiltinOps.h"
#include "mlir/IR/SymbolTable.h"
#include "mlir/Pass/Pass.h"
#include "llvm/ADT/BitVector.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/STLFunctionalExtras.h"
#include "llvm/ADT/Twine.h"

#include <string>

using namespace mlir;

namespace pyc {
namespace {

static bool isClockType(Type t) { return isa<pyc::ClockType>(t); }
static bool isResetType(Type t) { return isa<pyc::ResetType>(t); }
static bool isIntType(Type t) { return isa<IntegerType>(t); }

static bool isSequentialCut(Operation *op) {
  return isa<pyc::RegOp, pyc::DelayLineOp, pyc::FifoOp, pyc::AsyncMemNMOp, pyc::SyncMemNMOp, pyc::AsyncFifoOp, pyc::CdcSyncOp>(op);
}

struct FuncClockSummary {
  unsigned numArgs = 0;
  unsigned numResults = 0;

  // Argument numbers (in the callee signature) that are ClockType.
  llvm::SmallVector<unsigned> clockArgNums{};

  // For each result: bitvector over `clockArgNums` describing which clock
  // domains the value depends on through stateful cut points.
  llvm::SmallVector<llvm::BitVector> resultDomains{};

  // For each argument (by arg number): bitvector over `clockArgNums` describing
  // which clock domains sample values that depend on this argument through the
  // combinational graph.
  //
  // Used at call sites to reject passing a domain-specific value (derived from
  // some other clocked state) into a callee input that is sampled by a different
  // clock domain.
  llvm::SmallVector<llvm::BitVector> argSinkDomains{};
};

class ClockDomainCache {
public:
  ClockDomainCache(ModuleOp module, CombDepGraphCache &combCache) : module_(module), combCache_(combCache) {}

  bool hadError() const { return hadError_; }
  void setError() { hadError_ = true; }

  const FuncClockSummary *getFuncSummary(func::FuncOp func) {
    if (!func)
      return nullptr;

    Operation *key = func.getOperation();
    if (auto it = cache_.find(key); it != cache_.end())
      return it->second.get();

    if (func.isDeclaration() || func.getBody().empty())
      return nullptr;

    if (!inProgress_.insert(key).second) {
      func.emitError("recursive instance graph detected while checking clock domain legality");
      hadError_ = true;
      return nullptr;
    }

    auto summary = std::make_unique<FuncClockSummary>();
    summary->numArgs = static_cast<unsigned>(func.getNumArguments());
    summary->numResults = static_cast<unsigned>(func.getNumResults());

    for (auto [i, arg] : llvm::enumerate(func.getArguments())) {
      if (isClockType(arg.getType()))
        summary->clockArgNums.push_back(static_cast<unsigned>(i));
    }

    const unsigned numClks = static_cast<unsigned>(summary->clockArgNums.size());
    summary->argSinkDomains.resize(summary->numArgs);
    for (unsigned i = 0; i < summary->numArgs; ++i)
      summary->argSinkDomains[i].resize(numClks, false);
    summary->resultDomains.resize(summary->numResults);
    for (unsigned i = 0; i < summary->numResults; ++i)
      summary->resultDomains[i].resize(numClks, false);

    llvm::DenseMap<Value, unsigned> clockBitByValue;
    for (unsigned b = 0; b < numClks; ++b) {
      unsigned argNum = summary->clockArgNums[b];
      if (argNum < func.getNumArguments())
        clockBitByValue.try_emplace(func.getArgument(argNum), b);
    }

    ArrayAttr argNamesAttr = func->getAttrOfType<ArrayAttr>("arg_names");
    auto clockLabel = [&](unsigned bit) -> std::string {
      if (bit >= summary->clockArgNums.size())
        return std::string("<clk?>");
      unsigned argNum = summary->clockArgNums[bit];
      if (argNamesAttr && argNum < argNamesAttr.size()) {
        if (auto s = dyn_cast<StringAttr>(argNamesAttr[argNum]))
          return s.getValue().str();
      }
      return (llvm::Twine("clk#") + llvm::Twine(argNum)).str();
    };

    auto formatClockSet = [&](const llvm::BitVector &dom) -> std::string {
      std::string out = "{";
      bool first = true;
      for (int i = dom.find_first(); i >= 0; i = dom.find_next(i)) {
        if (!first)
          out += ", ";
        first = false;
        out += clockLabel(static_cast<unsigned>(i));
      }
      out += "}";
      return out;
    };

    llvm::DenseMap<Value, llvm::SmallVector<Value>> wireDrivers;
    func.walk([&](pyc::AssignOp a) {
      Value dst = a.getDst();
      if (!dst || !dst.getDefiningOp<pyc::WireOp>())
        return;
      wireDrivers[dst].push_back(a.getSrc());
    });

    class Analyzer {
    public:
      Analyzer(ModuleOp module,
               func::FuncOp func,
               FuncClockSummary &sum,
               llvm::DenseMap<Value, unsigned> &clockBitByValue,
               llvm::DenseMap<Value, llvm::SmallVector<Value>> &wireDrivers,
               ClockDomainCache &clockCache,
               CombDepGraphCache &combCache)
          : module_(module), func_(func), sum_(sum), clockBitByValue_(clockBitByValue), wireDrivers_(wireDrivers),
            clockCache_(clockCache), combCache_(combCache) {}

      llvm::BitVector domain(Value v) {
        return evalDeps(v, domMemo_, domVisiting_, emptyDom(),
                        [&](Value value, llvm::BitVector &out,
                            llvm::SmallVectorImpl<Value> &deps) {
                          collectDomainDeps(value, out, deps);
                        });
      }

      llvm::BitVector argDeps(Value v) {
        return evalDeps(v, argMemo_, argVisiting_, emptyArgs(),
                        [&](Value value, llvm::BitVector &out,
                            llvm::SmallVectorImpl<Value> &deps) {
                          collectArgDeps(value, out, deps);
                        });
      }

    private:
      llvm::BitVector emptyDom() const {
        llvm::BitVector v;
        v.resize(static_cast<unsigned>(sum_.clockArgNums.size()), false);
        return v;
      }
      llvm::BitVector emptyArgs() const {
        llvm::BitVector v;
        v.resize(static_cast<unsigned>(sum_.numArgs), false);
        return v;
      }

      llvm::BitVector domOfClock(Value clk) {
        llvm::BitVector out = emptyDom();
        auto it = clockBitByValue_.find(clk);
        if (it == clockBitByValue_.end()) {
          // Clocks must be explicit function args (Decision 0126).
          func_.emitError("clock domain verifier: clock value is not a function clock argument");
          clockCache_.setError();
          return out;
        }
        out.set(it->second);
        return out;
      }

      // Iterative post-order traversal so deep combinational chains do not
      // consume the C++ call stack; active-path cycles contribute an empty
      // domain.
      llvm::BitVector evalDeps(Value start,
                               llvm::DenseMap<Value, llvm::BitVector> &memo,
                               llvm::DenseSet<Value> &visiting,
                               llvm::BitVector empty,
                               llvm::function_ref<void(Value, llvm::BitVector &,
                                                       llvm::SmallVectorImpl<Value> &)>
                                   prepare) {
        if (!start || !isIntType(start.getType()))
          return empty;
        if (auto it = memo.find(start); it != memo.end())
          return it->second;
        if (!visiting.insert(start).second)
          return empty;

        struct Frame {
          Value value;
          llvm::BitVector out;
          llvm::SmallVector<Value, 4> deps;
          unsigned nextDep = 0;
        };

        auto makeFrame = [&](Value v) {
          Frame frame;
          frame.value = v;
          frame.out = empty;
          prepare(v, frame.out, frame.deps);
          return frame;
        };

        llvm::SmallVector<Frame, 16> stack;
        stack.push_back(makeFrame(start));
        while (!stack.empty()) {
          Frame &frame = stack.back();
          if (frame.nextDep < frame.deps.size()) {
            Value dep = frame.deps[frame.nextDep++];
            if (!dep || !isIntType(dep.getType()))
              continue;
            if (auto it = memo.find(dep); it != memo.end()) {
              frame.out |= it->second;
              continue;
            }
            if (!visiting.insert(dep).second)
              continue;
            stack.push_back(makeFrame(dep));
            continue;
          }

          Frame done = std::move(stack.pop_back_val());
          visiting.erase(done.value);
          memo.try_emplace(done.value, done.out);
          if (stack.empty())
            return done.out;
          stack.back().out |= done.out;
        }
        return empty;
      }

      Value combResultValue(pyc::CombOp comb, unsigned resIdx) {
        if (comb.getBody().empty())
          return {};
        Block &b = comb.getBody().front();
        auto yield = dyn_cast_or_null<pyc::YieldOp>(b.getTerminator());
        if (!yield || resIdx >= yield.getValues().size())
          return {};
        return yield.getValues()[resIdx];
      }

      void collectDomainDeps(Value v, llvm::BitVector &out,
                             llvm::SmallVectorImpl<Value> &deps) {
        if (auto barg = dyn_cast<BlockArgument>(v)) {
          (void)barg;
          return;
        }

        Operation *def = v.getDefiningOp();
        if (!def)
          return;

        if (auto r = dyn_cast<pyc::RegOp>(def)) {
          out = domOfClock(r.getClk());
          return;
        }
        if (auto delay = dyn_cast<pyc::DelayLineOp>(def)) {
          out = domOfClock(delay.getClk());
          return;
        }
        if (auto f = dyn_cast<pyc::FifoOp>(def)) {
          out = domOfClock(f.getClk());
          return;
        }
        if (auto m = dyn_cast<pyc::SyncMemNMOp>(def)) {
          out = domOfClock(m.getClk());
          return;
        }
        if (auto m = dyn_cast<pyc::AsyncMemNMOp>(def)) {
          out = domOfClock(m.getClk());
          return;
        }
        if (auto c = dyn_cast<pyc::CdcSyncOp>(def)) {
          out = domOfClock(c.getClk());
          return;
        }
        if (auto a = dyn_cast<pyc::AsyncFifoOp>(def)) {
          unsigned resIdx = 0;
          if (auto r = dyn_cast<OpResult>(v))
            resIdx = r.getResultNumber();
          // Results: (in_ready, out_valid, out_data)
          if (resIdx == 0)
            out = domOfClock(a.getInClk());
          else
            out = domOfClock(a.getOutClk());
          return;
        }
        if (isa<arith::ConstantOp, pyc::ConstantOp>(def))
          return;
        if (auto w = dyn_cast<pyc::WireOp>(def)) {
          (void)w;
          auto it = wireDrivers_.find(v);
          if (it != wireDrivers_.end())
            deps.append(it->second.begin(), it->second.end());
          return;
        }
        if (auto a = dyn_cast<pyc::AliasOp>(def)) {
          deps.push_back(a.getIn());
          return;
        }
        if (auto ra = dyn_cast<pyc::ResetActiveOp>(def)) {
          deps.push_back(ra.getRst());
          return;
        }
        if (auto comb = dyn_cast<pyc::CombOp>(def)) {
          unsigned resIdx = 0;
          if (auto r = dyn_cast<OpResult>(v))
            resIdx = r.getResultNumber();
          if (Value y = combResultValue(comb, resIdx))
            deps.push_back(y);
          return;
        }
        if (auto inst = dyn_cast<pyc::InstanceOp>(def)) {
          unsigned resIdx = 0;
          if (auto r = dyn_cast<OpResult>(v))
            resIdx = r.getResultNumber();
          collectInstanceDomainDeps(inst, resIdx, out, deps);
          return;
        }

        for (Value opnd : def->getOperands()) {
          if (opnd && (isIntType(opnd.getType()) || isa<pyc::ResetType>(opnd.getType())))
            deps.push_back(opnd);
        }
      }

      void collectInstanceDomainDeps(pyc::InstanceOp inst, unsigned resIdx,
                                     llvm::BitVector &out,
                                     llvm::SmallVectorImpl<Value> &deps) {
        auto calleeAttr = inst->getAttrOfType<FlatSymbolRefAttr>("callee");
        if (!calleeAttr) {
          inst.emitError("pyc.instance missing required `callee` attr");
          clockCache_.setError();
          return;
        }
        auto sym = SymbolTable::lookupSymbolIn(module_, calleeAttr.getValue());
        if (dyn_cast_or_null<pyc::ExtModuleOp>(sym)) {
          // External black-box boundary: the result inherits the union of its
          // operand clock domains (docs/external-modules.md).
          for (Value in : inst.getInputs())
            deps.push_back(in);
          return;
        }
        auto callee = dyn_cast_or_null<func::FuncOp>(sym);
        if (!callee) {
          inst.emitError("pyc.instance callee is not a func.func symbol: ") << calleeAttr.getValue();
          clockCache_.setError();
          return;
        }

        const FuncClockSummary *calleeSum = clockCache_.getFuncSummary(callee);
        if (!calleeSum)
          return;
        if (resIdx >= calleeSum->resultDomains.size())
          return;

        const llvm::BitVector &calleeDom = calleeSum->resultDomains[resIdx];
        auto inputs = inst.getInputs();
        for (int bit = calleeDom.find_first(); bit >= 0; bit = calleeDom.find_next(bit)) {
          unsigned clkBit = static_cast<unsigned>(bit);
          if (clkBit >= calleeSum->clockArgNums.size())
            continue;
          unsigned argNum = calleeSum->clockArgNums[clkBit];
          if (argNum >= inputs.size())
            continue;
          Value clk = inputs[argNum];
          auto it = clockBitByValue_.find(clk);
          if (it == clockBitByValue_.end()) {
            inst.emitError("clock domain verifier: instance clock operand is not a function clock argument");
            clockCache_.setError();
            continue;
          }
          out.set(it->second);
        }
      }

      void collectArgDeps(Value v, llvm::BitVector &out,
                          llvm::SmallVectorImpl<Value> &deps) {
        if (auto barg = dyn_cast<BlockArgument>(v)) {
          Operation *parent = barg.getOwner() ? barg.getOwner()->getParentOp() : nullptr;
          if (auto f = dyn_cast_or_null<func::FuncOp>(parent)) {
            if (f == func_)
              out.set(static_cast<unsigned>(barg.getArgNumber()));
            return;
          }
          if (auto comb = dyn_cast_or_null<pyc::CombOp>(parent)) {
            unsigned idx = static_cast<unsigned>(barg.getArgNumber());
            auto inputs = comb.getInputs();
            if (idx < inputs.size())
              deps.push_back(inputs[idx]);
          }
          return;
        }

        Operation *def = v.getDefiningOp();
        if (!def)
          return;

        if (isSequentialCut(def))
          return;
        if (isa<arith::ConstantOp, pyc::ConstantOp>(def))
          return;
        if (auto w = dyn_cast<pyc::WireOp>(def)) {
          (void)w;
          auto it = wireDrivers_.find(v);
          if (it != wireDrivers_.end())
            deps.append(it->second.begin(), it->second.end());
          return;
        }
        if (auto a = dyn_cast<pyc::AliasOp>(def)) {
          deps.push_back(a.getIn());
          return;
        }
        if (auto ra = dyn_cast<pyc::ResetActiveOp>(def)) {
          deps.push_back(ra.getRst());
          return;
        }
        if (auto comb = dyn_cast<pyc::CombOp>(def)) {
          unsigned resIdx = 0;
          if (auto r = dyn_cast<OpResult>(v))
            resIdx = r.getResultNumber();
          if (Value y = combResultValue(comb, resIdx))
            deps.push_back(y);
          return;
        }
        if (auto inst = dyn_cast<pyc::InstanceOp>(def)) {
          unsigned resIdx = 0;
          if (auto r = dyn_cast<OpResult>(v))
            resIdx = r.getResultNumber();
          auto calleeAttr = inst->getAttrOfType<FlatSymbolRefAttr>("callee");
          if (!calleeAttr) {
            inst.emitError("pyc.instance missing required `callee` attr");
            clockCache_.setError();
            return;
          }
          auto sym = SymbolTable::lookupSymbolIn(module_, calleeAttr.getValue());
          if (dyn_cast_or_null<pyc::ExtModuleOp>(sym)) {
            // External black-box boundary: depend on every input.
            for (Value in : inst.getInputs())
              deps.push_back(in);
            return;
          }
          auto callee = dyn_cast_or_null<func::FuncOp>(sym);
          if (!callee) {
            inst.emitError("pyc.instance callee is not a func.func symbol: ") << calleeAttr.getValue();
            clockCache_.setError();
            return;
          }
          const FuncCombSummary *combSum = combCache_.getFuncSummary(callee);
          if (!combSum || resIdx >= combSum->results.size())
            return;
          const CombResultSummary &rs = combSum->results[resIdx];
          auto inputs = inst.getInputs();
          unsigned n = std::min<unsigned>(static_cast<unsigned>(inputs.size()), rs.argDeps.size());
          for (unsigned i = 0; i < n; ++i) {
            if (rs.argDeps.test(i))
              deps.push_back(inputs[i]);
          }
          return;
        }

        for (Value opnd : def->getOperands()) {
          if (opnd && isIntType(opnd.getType()))
            deps.push_back(opnd);
        }
      }
      ModuleOp module_;
      func::FuncOp func_;
      FuncClockSummary &sum_;
      llvm::DenseMap<Value, unsigned> &clockBitByValue_;
      llvm::DenseMap<Value, llvm::SmallVector<Value>> &wireDrivers_;
      ClockDomainCache &clockCache_;
      CombDepGraphCache &combCache_;

      llvm::DenseMap<Value, llvm::BitVector> domMemo_;
      llvm::DenseSet<Value> domVisiting_;

      llvm::DenseMap<Value, llvm::BitVector> argMemo_;
      llvm::DenseSet<Value> argVisiting_;
    };

    Analyzer analyzer(module_, func, *summary, clockBitByValue, wireDrivers, *this, combCache_);

    auto checkSampled = [&](Operation *op, Value clk, ArrayRef<Value> sampled) {
      auto clkIt = clockBitByValue.find(clk);
      if (clkIt == clockBitByValue.end()) {
        op->emitError("clock domain verifier: sampled clock is not a function clock argument");
        hadError_ = true;
        return;
      }
      const unsigned clkBit = clkIt->second;

      for (Value v : sampled) {
        if (!v || !isIntType(v.getType()))
          continue;
        llvm::BitVector dom = analyzer.domain(v);
        llvm::BitVector bad = dom;
        if (clkBit < bad.size())
          bad.reset(clkBit);
        if (bad.any()) {
          op->emitError("clock-domain violation: sampled operand depends on ") << formatClockSet(dom)
                                                                              << " but is sampled by "
                                                                              << clockLabel(clkBit);
          hadError_ = true;
        }

        llvm::BitVector deps = analyzer.argDeps(v);
        for (int a = deps.find_first(); a >= 0; a = deps.find_next(a)) {
          unsigned argNum = static_cast<unsigned>(a);
          if (argNum >= summary->argSinkDomains.size())
            continue;
          if (isClockType(func.getArgument(argNum).getType()) || isResetType(func.getArgument(argNum).getType()))
            continue;
          summary->argSinkDomains[argNum].set(clkBit);
        }
      }
    };

    // Intra-function sampled-operand checks (no combinational cross-domain paths).
    func.walk([&](Operation *op) {
      if (auto r = dyn_cast<pyc::RegOp>(op)) {
        checkSampled(op, r.getClk(), {r.getEn(), r.getNext(), r.getInit()});
        return;
      }
      if (auto delay = dyn_cast<pyc::DelayLineOp>(op)) {
        checkSampled(op, delay.getClk(), {delay.getEn(), delay.getNext(), delay.getInit()});
        return;
      }
      if (auto f = dyn_cast<pyc::FifoOp>(op)) {
        checkSampled(op, f.getClk(), {f.getInValid(), f.getInData(), f.getOutReady()});
        return;
      }
      if (auto m = dyn_cast<pyc::SyncMemNMOp>(op)) {
        SmallVector<Value, 32> sampled;
        sampled.append(m.getRens().begin(), m.getRens().end());
        sampled.append(m.getRaddrs().begin(), m.getRaddrs().end());
        sampled.append(m.getWvalids().begin(), m.getWvalids().end());
        sampled.append(m.getWaddrs().begin(), m.getWaddrs().end());
        sampled.append(m.getWdatas().begin(), m.getWdatas().end());
        sampled.append(m.getWstrbs().begin(), m.getWstrbs().end());
        checkSampled(op, m.getClk(), sampled);
        return;
      }
      if (auto m = dyn_cast<pyc::AsyncMemNMOp>(op)) {
        SmallVector<Value, 32> sampled;
        sampled.append(m.getRens().begin(), m.getRens().end());
        sampled.append(m.getRaddrs().begin(), m.getRaddrs().end());
        sampled.append(m.getWvalids().begin(), m.getWvalids().end());
        sampled.append(m.getWaddrs().begin(), m.getWaddrs().end());
        sampled.append(m.getWdatas().begin(), m.getWdatas().end());
        sampled.append(m.getWstrbs().begin(), m.getWstrbs().end());
        checkSampled(op, m.getClk(), sampled);
        return;
      }
      if (auto a = dyn_cast<pyc::AsyncFifoOp>(op)) {
        checkSampled(op, a.getInClk(), {a.getInValid(), a.getInData()});
        checkSampled(op, a.getOutClk(), {a.getOutReady()});
        return;
      }
      // NOTE: cdc_sync is an explicit CDC primitive; its input may legally come
      // from another clock domain, so it is intentionally not checked here.
    });

    // Call-site checks: prevent passing a value derived from one domain into a
    // callee argument that is sampled by a different domain.
    func.walk([&](pyc::InstanceOp inst) {
      auto calleeAttr = inst->getAttrOfType<FlatSymbolRefAttr>("callee");
      if (!calleeAttr)
        return;
      auto sym = SymbolTable::lookupSymbolIn(module_, calleeAttr.getValue());
      auto callee = dyn_cast_or_null<func::FuncOp>(sym);
      if (!callee)
        return;

      const FuncClockSummary *calleeSum = getFuncSummary(callee);
      if (!calleeSum)
        return;

      auto inputs = inst.getInputs();
      // Ensure all callee clocks map to known caller clock args.
      for (unsigned cb = 0; cb < calleeSum->clockArgNums.size(); ++cb) {
        unsigned argNum = calleeSum->clockArgNums[cb];
        if (argNum >= inputs.size())
          continue;
        Value clk = inputs[argNum];
        if (!clockBitByValue.contains(clk)) {
          inst.emitError("clock domain verifier: instance clock operand is not a function clock argument");
          hadError_ = true;
        }
      }

      const unsigned argCount = std::min<unsigned>(calleeSum->numArgs, static_cast<unsigned>(inputs.size()));
      for (unsigned a = 0; a < argCount; ++a) {
        const llvm::BitVector &sinkDom = calleeSum->argSinkDomains[a];
        if (!sinkDom.any())
          continue;
        Value opnd = inputs[a];
        if (!opnd || !isIntType(opnd.getType()))
          continue;

        llvm::BitVector opndDom = analyzer.domain(opnd);
        if (!opndDom.any())
          continue;

        if (sinkDom.count() > 1) {
          inst.emitError("clock-domain violation: callee argument is sampled in multiple clock domains; "
                         "only domain-neutral values may be passed here");
          hadError_ = true;
          continue;
        }

        llvm::BitVector allowed;
        allowed.resize(numClks, false);
        for (int bit = sinkDom.find_first(); bit >= 0; bit = sinkDom.find_next(bit)) {
          unsigned cb = static_cast<unsigned>(bit);
          if (cb >= calleeSum->clockArgNums.size())
            continue;
          unsigned clkArgNum = calleeSum->clockArgNums[cb];
          if (clkArgNum >= inputs.size())
            continue;
          Value clk = inputs[clkArgNum];
          auto it = clockBitByValue.find(clk);
          if (it == clockBitByValue.end())
            continue;
          allowed.set(it->second);
        }

        llvm::BitVector bad = opndDom;
        llvm::BitVector allowedInv = allowed;
        allowedInv.flip();
        bad &= allowedInv;
        if (bad.any()) {
          inst.emitError("clock-domain violation: operand depends on ") << formatClockSet(opndDom)
                                                                        << " but callee samples this argument in "
                                                                        << formatClockSet(allowed);
          hadError_ = true;
        }
      }
    });

    // Result domains for callers.
    llvm::SmallVector<func::ReturnOp> returns;
    func.walk([&](func::ReturnOp r) { returns.push_back(r); });
    if (returns.size() != 1u) {
      func.emitError("expected exactly one func.return in a hardware module");
      hadError_ = true;
    } else {
      func::ReturnOp ret = returns.front();
      if (ret.getNumOperands() != summary->numResults) {
        ret.emitError("return arity mismatch for clock-domain summary: expected ")
            << summary->numResults << " values, got " << ret.getNumOperands();
        hadError_ = true;
      } else {
        for (unsigned i = 0; i < summary->numResults; ++i)
          summary->resultDomains[i] = analyzer.domain(ret.getOperand(i));
      }
    }

    const FuncClockSummary *out = summary.get();
    cache_.try_emplace(key, std::move(summary));
    inProgress_.erase(key);
    return out;
  }

private:
  ModuleOp module_;
  CombDepGraphCache &combCache_;
  llvm::DenseMap<Operation *, std::unique_ptr<FuncClockSummary>> cache_;
  llvm::DenseSet<Operation *> inProgress_;
  bool hadError_ = false;
};

struct CheckClockDomainsPass : public PassWrapper<CheckClockDomainsPass, OperationPass<ModuleOp>> {
  MLIR_DEFINE_EXPLICIT_INTERNAL_INLINE_TYPE_ID(CheckClockDomainsPass)

  StringRef getArgument() const override { return "pyc-check-clock-domains"; }
  StringRef getDescription() const override {
    return "Verify multi-clock/CDC legality (no combinational cross-domain paths; CDC only via explicit primitives)";
  }

  void runOnOperation() override {
    ModuleOp module = getOperation();
    CombDepGraphCache combCache(module);
    ClockDomainCache clockCache(module, combCache);

    for (func::FuncOp f : module.getOps<func::FuncOp>()) {
      // Only check hardware modules; other helper functions may exist.
      auto kind = f->getAttrOfType<StringAttr>("pyc.kind");
      if (!kind || kind.getValue() != "module")
        continue;
      (void)clockCache.getFuncSummary(f);
      if (clockCache.hadError())
        break;
    }

    if (clockCache.hadError())
      signalPassFailure();
  }
};

} // namespace

std::unique_ptr<::mlir::Pass> createCheckClockDomainsPass() { return std::make_unique<CheckClockDomainsPass>(); }

static PassRegistration<CheckClockDomainsPass> pass;

} // namespace pyc
