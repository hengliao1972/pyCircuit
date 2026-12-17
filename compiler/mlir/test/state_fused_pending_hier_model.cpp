#include MODEL_HEADER

#include <cassert>
#include <cstdint>
#include <iostream>

int main() {
  pyc::gen::state_fused_pending_hier model;
  std::uint64_t checksum = 0x9e3779b97f4a7c15ULL;
  std::uint8_t q = 0, q2 = 0, cq = 0;
  constexpr unsigned kCycles = 513;
  for (unsigned cycle = 0; cycle < kCycles; ++cycle) {
    const bool reset = cycle < 2 || cycle == 113 || cycle == 310 || cycle == 311;
    const bool en = cycle % 9 != 4 && cycle % 9 != 5;
    const bool sel = cycle % 3 == 1;
    // Quiet window: only the port enable moves around reset 310/311.
    const bool quiet = cycle >= 300 && cycle < 330;
    const std::uint8_t a = quiet ? 0x21 : static_cast<std::uint8_t>(cycle * 37 + 11);
    const std::uint8_t b = quiet ? 0x07 : static_cast<std::uint8_t>(cycle * 91 + 7);

    model.rst = pyc::cpp::Wire<1>(reset ? 1 : 0);
    model.en = pyc::cpp::Wire<1>(en ? 1 : 0);
    model.sel = pyc::cpp::Wire<1>(sel ? 1 : 0);
    model.a = pyc::cpp::Wire<8>(a);
    model.b = pyc::cpp::Wire<8>(b);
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

    // Software model: the parent's q samples the instance output as it was
    // before the edge; the leaf and the parent's q2 update on their enables.
    const std::uint8_t co = static_cast<std::uint8_t>(cq ^ a);
    if (reset) {
      q = 0;
      q2 = 0;
      cq = 0;
    } else {
      if (en)
        q = static_cast<std::uint8_t>(co + a);
      if (en && sel) {
        cq = static_cast<std::uint8_t>(a ^ b);
        q2 = static_cast<std::uint8_t>(a ^ b);
      }
    }
    assert(model.cq.value() == cq);
    assert(model.q.value() == q);
    assert(model.q2.value() == q2);
    assert(model.o.value() == static_cast<std::uint8_t>(q ^ q2));
    checksum ^= model.cq.value() + 0x9e3779b97f4a7c15ULL +
                (checksum << 6) + (checksum >> 2);
    checksum ^= model.o.value() + 0x517cc1b727220a95ULL +
                (checksum << 6) + (checksum >> 2);
  }
  std::cout << "cycles=" << kCycles << " checksum=" << checksum << "\n";
  return 0;
}
