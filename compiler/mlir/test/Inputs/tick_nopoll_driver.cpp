#include "tick_nopoll_instance.cpp"

#include <cstdint>
#include <cstdio>

namespace {

using Dut = pyc::gen::tick_nopoll_instance;

void posedge(Dut &dut) {
  dut.eval();
  dut.clock = pyc::cpp::Wire<1>(1);
  dut.tick_sample();
  dut.tick_commit();
  dut.eval();
}

void negedge(Dut &dut) {
  dut.clock = pyc::cpp::Wire<1>(0);
  dut.tick_sample();
  dut.tick_commit();
  dut.eval();
}

}  // namespace

// Drives the two-phase clock protocol over two clocked child instances and one
// combinational child instance. Prints the cycle count plus an output checksum
// so the default and --cpp-tick-nopoll models can be compared line by line.
int main() {
  Dut dut;
  constexpr unsigned kCycles = 64;
  constexpr unsigned kInit = 0xA5;
  unsigned d_hist[kCycles] = {};
  unsigned q_hist[kCycles] = {};
  unsigned long long checksum = 0;

  dut.clock = pyc::cpp::Wire<1>(0);
  dut.reset = pyc::cpp::Wire<1>(1);
  dut.enable = pyc::cpp::Wire<1>(1);
  dut.d = pyc::cpp::Wire<8>(0x5A);
  dut.mask = pyc::cpp::Wire<8>(0x0F);
  for (unsigned i = 0; i < 4; ++i) {
    posedge(dut);
    if (dut.q.word(0) != kInit) {
      std::printf("RESET_HOLD cycle=%u q=%llu expected=%u\n", i,
                  static_cast<unsigned long long>(dut.q.word(0)), kInit);
      return 1;
    }
    negedge(dut);
    if (dut.q.word(0) != kInit) {
      std::printf("RESET_HOLD_NEG cycle=%u q=%llu expected=%u\n", i,
                  static_cast<unsigned long long>(dut.q.word(0)), kInit);
      return 1;
    }
  }
  dut.reset = pyc::cpp::Wire<1>(0);

  for (unsigned i = 0; i < kCycles; ++i) {
    const unsigned d = (i * 7u + 3u) & 0xffu;
    d_hist[i] = d;
    dut.d = pyc::cpp::Wire<8>(d);
    posedge(dut);
    negedge(dut);
    q_hist[i] = static_cast<unsigned>(dut.q.word(0));
    if (dut.q0.word(0) != d) {
      std::printf("FIRST_EDGE cycle=%u q0=%llu d=%u\n", i,
                  static_cast<unsigned long long>(dut.q0.word(0)), d);
      return 1;
    }
    if (dut.comb_out.word(0) != (d & 0x0Fu)) {
      std::printf("COMB cycle=%u got=%llu expected=%u\n", i,
                  static_cast<unsigned long long>(dut.comb_out.word(0)), d & 0x0Fu);
      return 1;
    }
    checksum = checksum * 1315423911ull + q_hist[i] + 1ull;
  }

  // Two child registers in series: q is d delayed by one posedge (q0 is the
  // first child and samples d on the first post-reset edge).
  if (q_hist[0] != kInit) {
    std::printf("FIRST_CYCLE cycle=0 q=%u expected_init=%u\n", q_hist[0], kInit);
    return 1;
  }
  for (unsigned i = 1; i < kCycles; ++i) {
    if (q_hist[i] != d_hist[i - 1]) {
      std::printf("MISMATCH cycle=%u q=%u d[i-1]=%u\n", i, q_hist[i], d_hist[i - 1]);
      return 1;
    }
  }

  // Extra tick_sample() calls at the same clock level must not advance any
  // child state: the clocked children see no edge, the comb child is stateless.
  const unsigned q_before = static_cast<unsigned>(dut.q.word(0));
  const unsigned comb_before = static_cast<unsigned>(dut.comb_out.word(0));
  dut.tick_sample();
  dut.tick_commit();
  dut.eval();
  if (static_cast<unsigned>(dut.q.word(0)) != q_before ||
      static_cast<unsigned>(dut.comb_out.word(0)) != comb_before) {
    std::printf("NOEDGE_REPEAT q=%llu->%llu comb=%llu->%llu\n",
                static_cast<unsigned long long>(q_before),
                static_cast<unsigned long long>(dut.q.word(0)),
                static_cast<unsigned long long>(comb_before),
                static_cast<unsigned long long>(dut.comb_out.word(0)));
    return 1;
  }

  if (checksum == 0) {
    std::printf("empty checksum\n");
    return 1;
  }
  std::printf("cycles=%u checksum=%llu q_first=%u q_last=%u comb_last=%u\n",
              kCycles, static_cast<unsigned long long>(checksum), q_hist[0],
              q_hist[kCycles - 1], static_cast<unsigned>(dut.comb_out.word(0)));
  return 0;
}
