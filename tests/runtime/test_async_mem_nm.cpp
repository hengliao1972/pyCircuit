#include "pyc_async_mem.hpp"

#include <cassert>
#include <cstdint>
#include <cstdio>

using namespace pyc::cpp;

int main() {
  // 2 reads x 3 writes, 32 bytes x 32b.
  Wire<1> clk{0};
  Wire<1> rv0{1}, rv1{1};
  Wire<5> ra0{0}, ra1{0};
  Wire<1> wv0{0}, wv1{0}, wv2{0};
  Wire<5> wa0{0}, wa1{0}, wa2{0};
  Wire<32> wd0{0}, wd1{0}, wd2{0};
  Wire<4> ws0{0}, ws1{0}, ws2{0};

  const Wire<1> *rens[] = {&rv0, &rv1};
  const Wire<5> *raddrs[] = {&ra0, &ra1};
  Wire<32> rd0{0}, rd1{0};
  Wire<32> *rds[] = {&rd0, &rd1};
  const Wire<1> *wvs[] = {&wv0, &wv1, &wv2};
  const Wire<5> *was[] = {&wa0, &wa1, &wa2};
  const Wire<32> *wds[] = {&wd0, &wd1, &wd2};
  const Wire<4> *wss[] = {&ws0, &ws1, &ws2};

  static const std::uint8_t init[32] = {
      0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88,
  };
  using M = pycAsyncMemNM<5, 32, 32, 2, 3>;
  M m(clk, rens, raddrs, rds, wvs, was, wds, wss, init);

  // Time-0 init is visible.
  ra0 = Wire<5>{0};
  ra1 = Wire<5>{4};
  m.eval();
  assert(rd0.value() == 0x44332211u);
  assert(rd1.value() == 0x88776655u);

  // Higher write index wins a same-address conflict; reads see pre-write data
  // until the edge commits.
  wv0 = Wire<1>{1};
  wa0 = Wire<5>{8};
  wd0 = Wire<32>{0xAAAAAAAAu};
  ws0 = Wire<4>{0xFu};
  wv1 = Wire<1>{1};
  wa1 = Wire<5>{8};
  wd1 = Wire<32>{0xBBBBBBBBu};
  ws1 = Wire<4>{0xFu};
  wv2 = Wire<1>{0};
  ra0 = Wire<5>{8};
  ra1 = Wire<5>{8};
  m.eval();
  assert(rd0.value() == 0u); // pre-write
  clk = Wire<1>{1};
  m.tick_sample();
  m.tick_commit();
  m.eval();
  clk = Wire<1>{0};
  m.tick_sample();
  assert(rd0.value() == 0xBBBBBBBBu);
  assert(rd1.value() == 0xBBBBBBBBu);

  // Partial strobe on write port 2 only touches byte 1 at address 12.
  wv0 = Wire<1>{0};
  wv1 = Wire<1>{0};
  wv2 = Wire<1>{1};
  wa2 = Wire<5>{12};
  wd2 = Wire<32>{0x11223344u};
  ws2 = Wire<4>{0b0010u};
  ra0 = Wire<5>{12};
  ra1 = Wire<5>{12};
  m.eval();
  assert(rd0.value() == 0u);
  clk = Wire<1>{1};
  m.tick_sample();
  m.tick_commit();
  m.eval();
  clk = Wire<1>{0};
  m.tick_sample();
  assert(rd0.value() == 0x00003300u);

  // ren gates a combinational read to 0.
  wv2 = Wire<1>{0};
  rv0 = Wire<1>{0};
  ra0 = Wire<5>{0};
  m.eval();
  assert(rd0.value() == 0u);
  rv0 = Wire<1>{1};
  m.eval();
  assert(rd0.value() == 0x44332211u);

  // Out-of-range read is 0.
  ra0 = Wire<5>{31};
  m.eval();
  assert(rd0.value() == 0u);

  // A write is sampled once per rising edge: a counter kept in memory
  // advances by one per cycle under two-phase clocking.
  Wire<1> cclk{0}, cr{1}, cwv{1};
  Wire<5> caddr{0};
  Wire<32> crd{0}, cwd{0};
  Wire<4> cst{0xF};
  const Wire<1> *crens[] = {&cr};
  const Wire<5> *craddrs[] = {&caddr};
  Wire<32> *crdatas[] = {&crd};
  const Wire<1> *cwvs[] = {&cwv};
  const Wire<5> *cwaddrs[] = {&caddr};
  const Wire<32> *cwdatas[] = {&cwd};
  const Wire<4> *cwstrbs[] = {&cst};
  pycAsyncMemNM<5, 32, 32, 1, 1> cnt(cclk, crens, craddrs, crdatas, cwvs, cwaddrs, cwdatas, cwstrbs);
  auto settle = [&] {
    cnt.eval();
    cwd = Wire<32>{crd.value() + 1};
  };
  for (unsigned i = 0; i < 16; ++i) {
    settle();
    cclk = Wire<1>{1};
    cnt.tick_sample();
    cnt.tick_commit();
    settle();
    cclk = Wire<1>{0};
    cnt.tick_sample();
    cnt.tick_commit();
  }
  settle();
  assert(crd.value() == 16);

  puts("ASYNC_MEM_NM_TEST_OK");
  return 0;
}
