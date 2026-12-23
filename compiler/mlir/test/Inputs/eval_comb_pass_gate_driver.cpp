#include "eval_comb_pass_gate.cpp"

#include <cstdint>
#include <cstdio>

namespace {

using Dut = pyc::gen::CombPassGate;

// relay and konst are checked against their definition on every eval(); the
// register and the wire fixpoint (o, b) are pinned by the golden line the
// smoke script captured from the emitter before the gate existed, in both
// eval modes. A wrong early-out in eval_comb_pass() (a gate that returns
// while the dirty word is not clean) shows up as a stale b.
//
//   relay = in ^ 7        (port relay, combinational in the current input)
//   o     = y             (register: y' = rst ? 5 : x ^ relay)
//   b     = x             (the wire's stable fixpoint: b = w ^ relay with
//                          w = x ^ relay, so b = x)
//   konst = 7
//
}  // namespace

int main() {
  Dut dut;
  constexpr unsigned kCycles = 64;
  unsigned long long checksum = 0;
  unsigned fail = 0;

  dut.clk = pyc::cpp::Wire<1>(0);
  dut.rst = pyc::cpp::Wire<1>(1);
  dut.in = pyc::cpp::Wire<8>(0);

  auto step = [&](unsigned i, bool rst, unsigned in) {
    dut.rst = pyc::cpp::Wire<1>(rst ? 1 : 0);
    dut.in = pyc::cpp::Wire<8>(in);
    dut.eval();

    // The software model is only a sanity net for the reset phase; the
    // pinned golden line below is the real contract (captured from the
    // emitter before the gate existed).
    const unsigned relay = dut.relay.word(0);
    const unsigned o = dut.o.word(0);
    const unsigned b = dut.b.word(0);
    const unsigned konst = dut.konst.word(0);
    const unsigned wantRelay = (in ^ 7u) & 0xffu;
    if (relay != wantRelay) {
      std::printf("RELAY cycle=%u in=%u got=%u want=%u\n", i, in, relay, wantRelay);
      ++fail;
    }
    if (konst != 7u) {
      std::printf("KONST cycle=%u got=%u want=7\n", i, konst);
      ++fail;
    }
    checksum += relay + 3ull * o + 7ull * b + 11ull * konst;
    // A per-cycle trace of the two values that go through the gated pass.
    std::printf("T %u o=%u b=%u\n", i, o, b);

    // Clock edge: registers take their next value.
    dut.clk = pyc::cpp::Wire<1>(1);
    dut.tick_sample();
    dut.tick_commit();
    dut.clk = pyc::cpp::Wire<1>(0);
    dut.tick_sample();
    dut.tick_commit();
  };

  // Reset for 4 cycles.
  for (unsigned i = 0; i < 4; ++i)
    step(i, /*rst=*/true, 0);
  for (unsigned i = 0; i < kCycles; ++i)
    step(i, /*rst=*/false, (i * 7u + 3u) & 0xffu);
  if (fail) {
    std::printf("FAIL mismatches=%u\n", fail);
    return 1;
  }
  std::printf("cycles=%u checksum=%llu relay_last=%u o_last=%u b_last=%u konst_last=%u\n", kCycles,
              checksum, dut.relay.word(0), dut.o.word(0), dut.b.word(0), dut.konst.word(0));
  return 0;
}
