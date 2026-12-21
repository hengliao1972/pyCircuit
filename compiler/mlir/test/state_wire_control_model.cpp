#include MODEL_HEADER

#include <cassert>
#include <cstdint>
#include <iostream>

int main() {
  pyc::gen::state_wire_control model;
  std::uint64_t checksum = 0x9e3779b97f4a7c15ULL;
  bool qa = false;
  std::uint8_t qb = 0;
  constexpr unsigned kCycles = 257;
  for (unsigned cycle = 0; cycle < kCycles; ++cycle) {
    const bool reset = cycle < 2 || cycle == 113;
    const bool en = cycle % 9 != 4 && cycle % 9 != 5;
    const bool in = (cycle % 3) == 1;
    const std::uint8_t din = static_cast<std::uint8_t>(cycle * 37 + 11);
    model.rst = pyc::cpp::Wire<1>(reset ? 1 : 0);
    model.en = pyc::cpp::Wire<1>(en ? 1 : 0);
    model.in = pyc::cpp::Wire<1>(in ? 1 : 0);
    model.din = pyc::cpp::Wire<8>(din);
    model.clk = pyc::cpp::Wire<1>(0);
    model.eval();
    model.tick_sample();
    model.tick_commit();
    model.eval();
    model.clk = pyc::cpp::Wire<1>(1);
    model.eval();
    model.tick_sample();
    model.tick_commit();
    model.eval();

    const bool oldQa = qa;
    if (reset) {
      qa = false;
      qb = 0;
    } else if (en) {
      qa = in;
      if (oldQa)
        qb = din;
    }
    assert(model.qa.value() == (qa ? 1 : 0));
    assert(model.qb.value() == qb);
    checksum ^= model.qa.value() + 0x9e3779b97f4a7c15ULL +
                (checksum << 6) + (checksum >> 2);
    checksum ^= model.qb.value() + 0x517cc1b727220a95ULL +
                (checksum << 6) + (checksum >> 2);
  }
  std::cout << "cycles=" << kCycles << " checksum=" << checksum << "\n";
  return 0;
}
