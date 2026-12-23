#include "eval_once_per_eval.cpp"

#include <cstdint>
#include <cstdio>

namespace {

using Dut = pyc::gen::OncePerEval;

// Hand-written checks cover the two paths this gate owns:
//   relay = in ^ 7   (port relay, must be fresh for the current inputs after
//                     every eval(), in both eval modes)
//   konst = 7        (constant-driven output port)
// The reg path through the wire pseudo-cycle (o) is pinned by a golden line
// in the smoke script, captured from the emitter before this gate existed.
}  // namespace

// Drives @OncePerEval through reset and 64 cycles with a deterministic
// stimulus. Prints one line: cycles, a checksum of all three outputs, and
// the last outputs.
int main() {
  Dut dut;
  constexpr unsigned kCycles = 64;
  unsigned long long checksum = 0;

  dut.clk = pyc::cpp::Wire<1>(0);
  dut.rst = pyc::cpp::Wire<1>(1);
  dut.in = pyc::cpp::Wire<8>(0);
  dut.k = pyc::cpp::Wire<8>(0);

  auto step = [&](unsigned i, bool rst, unsigned in, unsigned k, unsigned &fail) {
    dut.rst = pyc::cpp::Wire<1>(rst ? 1 : 0);
    dut.in = pyc::cpp::Wire<8>(in);
    dut.k = pyc::cpp::Wire<8>(k);
    dut.eval();
    const unsigned relay = dut.relay.word(0);
    const unsigned o = dut.o.word(0);
    const unsigned konst = dut.konst.word(0);
    // Combinational outputs for the *current* inputs.
    const unsigned wantRelay = (in ^ 7u) & 0xffu;
    if (relay != wantRelay) {
      std::printf("RELAY cycle=%u in=%u got=%u want=%u\n", i, in, relay, wantRelay);
      ++fail;
    }
    if (konst != 7u) {
      // Checks the constant's value as seen by an output port.
      std::printf("KONST cycle=%u got=%u want=7\n", i, konst);
      ++fail;
    }
    checksum += relay + 3ull * o + 5ull * konst;
    // Clock edge: registers take their next value.
    dut.clk = pyc::cpp::Wire<1>(1);
    dut.tick_sample();
    dut.tick_commit();
    dut.clk = pyc::cpp::Wire<1>(0);
    dut.tick_sample();
    dut.tick_commit();
  };

  unsigned fail = 0;
  // Reset for 4 cycles.
  for (unsigned i = 0; i < 4; ++i)
    step(i, /*rst=*/true, 0, 0, fail);
  for (unsigned i = 0; i < kCycles; ++i) {
    const unsigned in = (i * 7u + 3u) & 0xffu;
    const unsigned k = (i * 13u + 1u) & 0xffu;
    step(i, /*rst=*/false, in, k, fail);
  }
  if (fail) {
    std::printf("FAIL mismatches=%u\n", fail);
    return 1;
  }
  std::printf("cycles=%u checksum=%llu relay_last=%u o_last=%u konst_last=%u\n", kCycles,
              checksum, dut.relay.word(0), dut.o.word(0), dut.konst.word(0));
  return 0;
}
