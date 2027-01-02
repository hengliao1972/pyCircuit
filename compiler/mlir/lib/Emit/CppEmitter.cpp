#include "CppEmitterImpl.h"

using namespace mlir;

namespace pyc {
namespace cpp_emit {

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

static LogicalResult emitFunc(func::FuncOp f, llvm::raw_ostream &os,
                              const CppEmitterOptions &opts,
                              const ObservationPlans &probePlans) {
  CppFuncEmitter emitter(f, os, opts, probePlans);
  return emitter.run();
}

CppFuncEmitter::CppFuncEmitter(func::FuncOp func, llvm::raw_ostream &stream,
                               const CppEmitterOptions &options,
                               const ObservationPlans &plans)
    : f(func), os(stream), opts(options), probePlans(plans),
      top(f.getBody().front()) {}

LogicalResult CppFuncEmitter::run() {
  if (!f.isDeclaration() && !getFuncPlacementSummary(f))
    return f.emitError(
        "C++ member placement missing; run pyc-cpp-placement before emit");

  if (!llvm::hasSingleElement(f.getBody()))
    return f.emitError("C++ emitter currently supports single-block functions only");
  schedule = readEmissionSchedule(f);
  if (failed(schedule))
    return failure();

  if (failed(emitHeaderAndPorts()))
    return failure();
  if (failed(analyzeStateLoops()))
    return failure();
  if (failed(analyzeEvalGateAndInstances()))
    return failure();
  if (failed(emitMembers()))
    return failure();
  if (failed(emitBindings()))
    return failure();
  if (failed(emitConstructor()))
    return failure();
  if (failed(buildLaneMarkTable()))
    return failure();
  if (failed(emitEvalCombPass()))
    return failure();
  if (failed(planParallelStages()))
    return failure();
  if (failed(emitInstanceHelpers()))
    return failure();
  if (failed(emitEval()))
    return failure();
  if (failed(emitTick()))
    return failure();
  return success();
}

} // namespace cpp_emit

using namespace cpp_emit;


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
