#include MODEL_HEADER

#include <cassert>
#include <cstdint>
#include <iostream>

int main() {
  pyc::gen::delay_tap_gate_refresh model;
  std::uint8_t history[4] = {0, 0, 0, 0};
  constexpr unsigned kCycles = 24;
  for (unsigned cycle = 0; cycle < kCycles; ++cycle) {
    const bool reset = cycle == 0;
    const std::uint8_t input = cycle == 0 ? 0 : 5;
    model.rst = pyc::cpp::Wire<1>(reset ? 1 : 0);
    pyc::cpp::Wire<8> pyc::gen::delay_tap_gate_refresh::*inputs[16] = {
&pyc::gen::delay_tap_gate_refresh::i0, &pyc::gen::delay_tap_gate_refresh::i1, &pyc::gen::delay_tap_gate_refresh::i2, &pyc::gen::delay_tap_gate_refresh::i3, &pyc::gen::delay_tap_gate_refresh::i4, &pyc::gen::delay_tap_gate_refresh::i5, &pyc::gen::delay_tap_gate_refresh::i6, &pyc::gen::delay_tap_gate_refresh::i7, &pyc::gen::delay_tap_gate_refresh::i8, &pyc::gen::delay_tap_gate_refresh::i9, &pyc::gen::delay_tap_gate_refresh::i10, &pyc::gen::delay_tap_gate_refresh::i11, &pyc::gen::delay_tap_gate_refresh::i12, &pyc::gen::delay_tap_gate_refresh::i13, &pyc::gen::delay_tap_gate_refresh::i14, &pyc::gen::delay_tap_gate_refresh::i15};
    for (unsigned k = 0; k < 16; ++k)
      model.*inputs[k] = pyc::cpp::Wire<8>(input);
    model.step();
    if (reset) {
      for (auto &value : history)
        value = 0;
    } else {
      history[3] = history[2];
      history[2] = history[1];
      history[1] = history[0];
      history[0] = input;
    }
    assert(model.tap.value() == history[2]);
    assert(model.q.value() == history[3]);
  }
  std::cout << "cycles=" << kCycles << "\n";
  return 0;
}
