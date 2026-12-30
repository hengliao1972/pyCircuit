#include MODEL_HEADER

#include <cassert>
#include <cstdint>
#include <iostream>

int main() {
  pyc::gen::delay_tap_wake model;
  std::uint8_t history[3] = {0, 0, 0};
  constexpr unsigned kCycles = 24;
  for (unsigned cycle = 0; cycle < kCycles; ++cycle) {
    const bool reset = cycle == 0;
    const std::uint8_t input = cycle == 0 ? 0 : 5;
    model.rst = pyc::cpp::Wire<1>(reset ? 1 : 0);
    pyc::cpp::Wire<8> pyc::gen::delay_tap_wake::*inputs[16] = {
&pyc::gen::delay_tap_wake::i0, &pyc::gen::delay_tap_wake::i1, &pyc::gen::delay_tap_wake::i2, &pyc::gen::delay_tap_wake::i3, &pyc::gen::delay_tap_wake::i4, &pyc::gen::delay_tap_wake::i5, &pyc::gen::delay_tap_wake::i6, &pyc::gen::delay_tap_wake::i7, &pyc::gen::delay_tap_wake::i8, &pyc::gen::delay_tap_wake::i9, &pyc::gen::delay_tap_wake::i10, &pyc::gen::delay_tap_wake::i11, &pyc::gen::delay_tap_wake::i12, &pyc::gen::delay_tap_wake::i13, &pyc::gen::delay_tap_wake::i14, &pyc::gen::delay_tap_wake::i15};
    for (unsigned k = 0; k < 16; ++k)
      model.*inputs[k] = pyc::cpp::Wire<8>(input);
    model.step();
    if (reset) {
      history[0] = history[1] = history[2] = 0;
    } else {
      history[2] = history[1];
      history[1] = history[0];
      history[0] = input;
    }
    assert(model.tap.value() == history[2]);
    assert(model.out.value() == static_cast<std::uint8_t>(history[2] + 1));
  }
  std::cout << "cycles=" << kCycles << "\n";
  return 0;
}
