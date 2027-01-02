#include "fifo_loopback.cpp"

#include <cstdio>

int main() {
  pyc::gen::fifo_loopback dut;
  auto count = [&]() {
    dut.step();
    return dut.pyc_fifo_1_inst.debug_count();
  };
  dut.rst = pyc::cpp::Wire<1>(1);
  dut.in_valid = pyc::cpp::Wire<1>(0);
  dut.in_data = pyc::cpp::Wire<8>(0xAA);
  dut.out_ready = pyc::cpp::Wire<1>(0);
  dut.step();

  dut.rst = pyc::cpp::Wire<1>(0);
  dut.in_valid = pyc::cpp::Wire<1>(1);
  const unsigned push0 = count();
  const unsigned push1 = count();
  const unsigned push2 = count();
  dut.in_valid = pyc::cpp::Wire<1>(0);
  dut.out_ready = pyc::cpp::Wire<1>(1);
  const unsigned pop0 = count();
  const unsigned pop1 = count();
  std::printf("push=%u,%u,%u pop=%u,%u\n", push0, push1, push2, pop0, pop1);
  return 0;
}
