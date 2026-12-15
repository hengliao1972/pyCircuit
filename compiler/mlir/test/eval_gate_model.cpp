// Eval-gate equivalence driver: the same binary protocol runs against models
// emitted with and without --cpp-eval-gate; the printed checksum must match.
#include MODEL_HEADER

#include <cstdint>
#include <cstdio>

namespace {

std::uint64_t mix(std::uint64_t hash, std::uint64_t value) {
  hash ^= value;
  hash *= 1099511628211ull;
  return hash;
}

} // namespace

int main() {
  pyc::gen::eval_gate_model dut;
  dut.clk = pyc::cpp::Wire<1>(0);
  dut.rst = pyc::cpp::Wire<1>(1);
  dut.a = pyc::cpp::Wire<8>(0);
  dut.b = pyc::cpp::Wire<8>(0);
  dut.eval();

  auto step = [&]() {
    dut.clk = pyc::cpp::Wire<1>(1);
    dut.eval();
    dut.tick_sample();
    dut.tick_commit();
    dut.eval();
    dut.clk = pyc::cpp::Wire<1>(0);
    dut.eval();
    dut.tick_sample();
    dut.tick_commit();
    dut.eval();
  };

  std::uint64_t cycles = 0;
  std::uint64_t checksum = 1469598103934665603ull;
  for (int i = 0; i < 4; ++i)
    step();
  dut.rst = pyc::cpp::Wire<1>(0);
  dut.eval();

  for (int i = 0; i < 2000; ++i) {
    dut.a = pyc::cpp::Wire<8>((static_cast<std::uint64_t>(i) * 37u + 11u) & 0xffu);
    dut.b = pyc::cpp::Wire<8>((static_cast<std::uint64_t>(i) * 97u + 3u) & 0xffu);
    step();
    checksum = mix(checksum, dut.sum.value());
    checksum = mix(checksum, dut.state.value());
    ++cycles;
    if ((i % 97) == 0) {
      // Idle window: no input change and no edge must leave outputs stable.
      for (int j = 0; j < 3; ++j) {
        dut.eval();
        checksum = mix(checksum, dut.sum.value());
        checksum = mix(checksum, dut.state.value());
      }
    }
  }

  std::printf("cycles=%llu checksum=%llu\n",
              static_cast<unsigned long long>(cycles),
              static_cast<unsigned long long>(checksum));
  return 0;
}
