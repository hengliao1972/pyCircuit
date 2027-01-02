#include DUT_CPP

#include <cstdint>
#include <iostream>

// FIXED_POINT=1: the module carries two comb-granularity cycles (a1 <- wb <-
// b1 <- a2, and inst.out -> s1 -> inst.fb), so eval() runs the fixed-point
// path whose eval_comb_pass() can be driven directly. FIXED_POINT=0: the plain
// interleaved x/y chains take the single-pass topological schedule.
#ifndef FIXED_POINT
#define FIXED_POINT 1
#endif

namespace {

using Dut = pyc::gen::DUT_NAME;

int fail(const char *message) {
  std::cerr << "comb word dispatch gate: " << message << "\n";
  return 1;
}

std::uint8_t u8(const pyc::cpp::Wire<8> &value) {
  return static_cast<std::uint8_t>(value.word(0));
}

// x_i = x_{i-1} + 1 from x0 = p + 3; y_i = y_{i-1} + 3 from y0 = q ^ 15.
int expectChain(const Dut &dut, unsigned p, unsigned q) {
  if (u8(dut.x39) != ((p + 42u) & 0xFFu))
    return fail("x39");
  if (u8(dut.y39) != (((q ^ 0x0Fu) + 117u) & 0xFFu))
    return fail("y39");
  return 0;
}

#if FIXED_POINT
// a2 = a + 1, b1 = a2 ^ 0xAA, a1 = a | b1, inst_out = b1 + 2 + k8,
// s1 = inst_out ^ 51; k70 and k130 are the wide top-level constants.
int expectCycle(const Dut &dut, unsigned a) {
  const unsigned b1 = ((a + 1u) & 0xFFu) ^ 0xAAu;
  if (u8(dut.a1) != ((a | b1) & 0xFFu))
    return fail("a1");
  if (u8(dut.b1) != b1)
    return fail("b1");
  if (u8(dut.inst_out) != ((b1 + 9u) & 0xFFu))
    return fail("inst_out");
  if (u8(dut.s1) != (((b1 + 9u) & 0xFFu) ^ 0x33u))
    return fail("s1");
  if (dut.k70.word(0) != 0xCBA987654321FEDCull || dut.k70.word(1) != 0x2Dull)
    return fail("k70");
  if (dut.k130.word(0) != 0x123456789ABCDEFull ||
      dut.k130.word(1) != 0x5555AAAA5555AAAAull || dut.k130.word(2) != 0x2ull)
    return fail("k130");
  return 0;
}
#endif

} // namespace

int main() {
  Dut dut;
  dut.p = pyc::cpp::Wire<8>(0x11);
  dut.q = pyc::cpp::Wire<8>(0x22);
#if FIXED_POINT
  dut.a = pyc::cpp::Wire<8>(0x40);
#endif

  // Every comb starts dirty: both dirty words and both cycles initialize.
  dut.eval();
  if (expectChain(dut, 0x11, 0x22))
    return 1;
#if FIXED_POINT
  if (expectCycle(dut, 0x40))
    return 1;
#endif
  dut.eval();
  if (expectChain(dut, 0x11, 0x22))
    return 1;

  // A wake entering the x chain (or both chains) at the bottom of a run is
  // carried to its top through both dirty words within one pass.
  const unsigned inputs[][2] = {{0x7F, 0x22}, {0x7F, 0x9C}, {0x01, 0xFE}};
  for (const auto &in : inputs) {
    dut.p = pyc::cpp::Wire<8>(in[0]);
    dut.q = pyc::cpp::Wire<8>(in[1]);
#if FIXED_POINT
    dut.eval_comb_pass();
    if (!dut._pyc_comb_dirty.empty())
      return fail("run wake needed a second comb pass");
#endif
    dut.eval();
    if (expectChain(dut, in[0], in[1]))
      return 1;
  }

  unsigned lcg = 12345;
  for (int round = 0; round < 200; ++round) {
    lcg = lcg * 1103515245u + 12345u;
    const unsigned p = (lcg >> 16) & 0xFFu;
    const unsigned q = (lcg >> 24) & 0xFFu;
    const unsigned a = (lcg >> 8) & 0xFFu;
    dut.p = pyc::cpp::Wire<8>(p);
    dut.q = pyc::cpp::Wire<8>(q);
#if FIXED_POINT
    dut.a = pyc::cpp::Wire<8>(a);
#endif
    dut.eval();
    if (expectChain(dut, p, q))
      return 1;
#if FIXED_POINT
    dut.eval();
    if (expectCycle(dut, a))
      return 1;
#endif
  }

  std::cout << "ok comb word dispatch\n";
  return 0;
}
