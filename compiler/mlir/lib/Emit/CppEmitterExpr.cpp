#include "CppEmitterImpl.h"

using namespace mlir;

namespace pyc {
namespace cpp_emit {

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

// Loop-aware delay tap read. Empty delayLoopLines = per-object expression.
std::string delayTapReadExpr(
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

LogicalResult emitCombAssign(Operation &op, llvm::raw_ostream &os, NameTable &nt,
                             CppEmitterPlacementState *ps,
                             const llvm::DenseMap<int64_t, llvm::SmallVector<pyc::DelayLineOp>> *delayLoopLines,
                             llvm::StringRef structName) {
  if (ps) {
    for (Value v : op.getOperands())
      (void)ps->emitLocalDeclIfNeeded(v, v.getType(), nt.get(v), os);
  }
  if (auto c = dyn_cast<arith::ConstantOp>(op)) {
    auto value = dyn_cast<IntegerAttr>(c.getValue());
    unsigned w = bitWidth(c.getType());
    if (!value || w == 0)
      return c.emitError(
          "C++ emitter only supports integer arith.constant values");
    const llvm::APInt &bits = value.getValue();
    unsigned words = (w + 63u) / 64u;
    assignExpr(c.getResult(), c.getType(), os, nt,
               [&](llvm::raw_ostream &e) {
                 if (words == 1) {
                   e << "pyc::cpp::Wire<" << w << ">(0x"
                     << llvm::utohexstr(bits.extractBitsAsZExtValue(w, 0u))
                     << "ull)";
                   return;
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
               },
               ps);
    return success();
  }
  if (auto c = dyn_cast<pyc::ConstantOp>(op)) {
    unsigned w = bitWidth(c.getType());
    if (w == 0)
      return c.emitError("invalid constant width");
    auto v = c.getValueAttr().getValue();
    unsigned words = (w + 63u) / 64u;
    assignExpr(c.getResult(), c.getType(), os, nt,
               [&](llvm::raw_ostream &e) {
                 if (words == 1) {
                   e << "pyc::cpp::Wire<" << w << ">(0x"
                     << llvm::utohexstr(v.getRawData()[0]) << "ull)";
                   return;
                 }
                 e << "pyc::cpp::Wire<" << w << ">({";
                 for (unsigned i = 0; i < words; i++) {
                   if (i)
                     e << ", ";
                   std::uint64_t word = v.getRawData()[i];
                   e << "0x" << llvm::utohexstr(word) << "ull";
                 }
                 e << "})";
               },
               ps);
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

} // namespace cpp_emit
} // namespace pyc
