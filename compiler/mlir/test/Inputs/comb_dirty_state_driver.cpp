#include "comb_dirty_state.cpp"

#include <cstdint>
#include <iostream>

namespace {

using Dut = pyc::gen::comb_dirty_state;

int fail(const char *message) {
  std::cerr << "comb dirty state gate: " << message << "\n";
  return 1;
}

} // namespace

int main() {
  Dut dut;
  dut.rst = pyc::cpp::Wire<1>(0);
  dut.enable = pyc::cpp::Wire<1>(0);

  dut.step();
  if (dut.current.word(0) != 0)
    return fail("idle state design changed its output");

  dut.enable = pyc::cpp::Wire<1>(1);
  dut.step();
  if (dut.current.word(0) != 1)
    return fail("post-commit comb did not expose the new register value");

  dut.step();
  if (dut.current.word(0) != 2)
    return fail("enabled register did not advance");

  dut.enable = pyc::cpp::Wire<1>(0);
  dut.step();
  if (dut.current.word(0) != 2)
    return fail("disabled register changed its value");

  dut.rst = pyc::cpp::Wire<1>(1);
  dut.step();
  if (dut.current.word(0) != 0)
    return fail("reset did not restore the visible register output");

  std::cout << "ok post-commit current=" << dut.current.word(0) << "\n";
  return 0;
}
