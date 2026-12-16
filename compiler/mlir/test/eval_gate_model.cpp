// Eval-gate driver: the gated model must track a software model, including
// across idle eval() calls that change no input.
#include MODEL_HEADER

#include <cassert>
#include <cstdint>

namespace {

// c1 = a + b, then 15 stages alternating xor a / add b.
std::uint8_t chain(std::uint8_t a, std::uint8_t b) {
  std::uint8_t x = static_cast<std::uint8_t>(a + b);
  for (int k = 1; k < 16; ++k)
    x = (k & 1) ? static_cast<std::uint8_t>(x ^ a) : static_cast<std::uint8_t>(x + b);
  return x;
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
  // state takes chain(a, b) at the edge and sum = state + chain(a, b).
  auto expect = [&](std::uint8_t next) {
    assert(dut.state.value() == next);
    assert(dut.sum.value() == static_cast<std::uint8_t>(next + next));
  };

  for (int i = 0; i < 4; ++i)
    step();
  dut.rst = pyc::cpp::Wire<1>(0);
  dut.eval();

  for (int i = 0; i < 2000; ++i) {
    const auto a = static_cast<std::uint8_t>(i * 37 + 11);
    const auto b = static_cast<std::uint8_t>(i * 97 + 3);
    dut.a = pyc::cpp::Wire<8>(a);
    dut.b = pyc::cpp::Wire<8>(b);
    step();
    for (int j = i % 97 == 0 ? 3 : 0; j >= 0; --j) {
      // Idle eval() calls change no input and must keep the outputs.
      if (j > 0)
        dut.eval();
      expect(chain(a, b));
    }
  }
}
