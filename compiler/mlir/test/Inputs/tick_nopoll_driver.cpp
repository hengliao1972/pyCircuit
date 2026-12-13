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

// Drives the two-phase clock protocol over two clocked child instances and
// prints the cycle count plus an output checksum, so the default and
// --cpp-tick-nopoll models can be compared line by line.
int main() {
  Dut dut;
  constexpr unsigned kCycles = 64;
  unsigned d_hist[kCycles] = {};
  unsigned q_hist[kCycles] = {};
  unsigned long long checksum = 0;

  dut.clock = pyc::cpp::Wire<1>(0);
  dut.reset = pyc::cpp::Wire<1>(1);
  dut.enable = pyc::cpp::Wire<1>(1);
  dut.d = pyc::cpp::Wire<8>(0);
  for (unsigned i = 0; i < 4; ++i) {
    posedge(dut);
    negedge(dut);
  }
  dut.reset = pyc::cpp::Wire<1>(0);

  for (unsigned i = 0; i < kCycles; ++i) {
    const unsigned d = (i * 7u + 3u) & 0xffu;
    d_hist[i] = d;
    dut.d = pyc::cpp::Wire<8>(d);
    posedge(dut);
    negedge(dut);
    q_hist[i] = static_cast<unsigned>(dut.q.word(0));
    checksum = checksum * 1315423911ull + q_hist[i] + 1ull;
  }

  // Two child registers in series: q is d delayed by one posedge.
  for (unsigned i = 1; i < kCycles; ++i) {
    if (q_hist[i] != d_hist[i - 1]) {
      std::printf("MISMATCH cycle=%u q=%u d[i-1]=%u\n", i, q_hist[i], d_hist[i - 1]);
      return 1;
    }
  }
  if (checksum == 0) {
    std::printf("empty checksum\n");
    return 1;
  }
  std::printf("cycles=%u checksum=%llu q_first=%u q_last=%u\n", kCycles,
              static_cast<unsigned long long>(checksum), q_hist[0], q_hist[kCycles - 1]);
  return 0;
}
