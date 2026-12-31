#include "CppEmitterImpl.h"

using namespace mlir;

namespace pyc {
namespace cpp_emit {

LogicalResult CppFuncEmitter::emitBindings() {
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
  fastEdge = fastClkUnique && !fastClkName.empty();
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

  hasPrimitiveBindings =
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
  return success();
}

LogicalResult CppFuncEmitter::emitConstructor() {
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
  return success();
}

LogicalResult CppFuncEmitter::buildLaneMarkTable() {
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
  llvm::DenseMap<int64_t, LoopMarkInfo> loopMarks;
  std::size_t laneMarkWords = 0;
  std::vector<std::uint64_t> fusedVisit;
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
  return success();
}

} // namespace cpp_emit
} // namespace pyc
