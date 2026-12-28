// Narrow (<= 8 bit, one byte) vs wide Bits storage: value semantics, RegLoop /
// DelayLoop lanes mixing narrow and wide wires, InputFingerprint.
// Built twice by run_bits_narrow.sh (PYC_BITS_NARROW=1 and =0).
#include <cassert>
#include <cstdio>
#include <random>
#include "pyc_bits.hpp"
#include "pyc_state_loop.hpp"
#include "pyc_change_detect.hpp"
using namespace pyc::cpp;

// reference model: plain uint64 arithmetic mod 2^W
template <unsigned W> struct T {
  static void run(std::mt19937_64 &rng, long &n) {
    static_assert(Bits<W>::kNarrow == (PYC_BITS_NARROW && W <= 8));
    const std::uint64_t m = W == 64 ? ~0ull : (1ull << W) - 1;
    static_assert(sizeof(Bits<W>) == ((PYC_BITS_NARROW && W <= 8) ? 1 : 8 * ((W + 63) / 64)));
    for (int it = 0; it < 4000; ++it) {
      std::uint64_t x = rng(), y = rng();
      Bits<W> a(x), b(y);
      std::uint64_t ax = x & m, by = y & m;
      assert(a.value() == ax && a.word(0) == ax && a.word(1) == 0);
      assert((a + b).value() == ((ax + by) & m));
      assert((a - b).value() == ((ax - by) & m));
      assert((a * b).value() == ((ax * by) & m));
      assert((a & b).value() == (ax & by));
      assert((a | b).value() == (ax | by));
      assert((a ^ b).value() == (ax ^ by));
      assert((~a).value() == ((~ax) & m));
      assert((a == b) == (ax == by));
      assert((a < b) == (ax < by));
      assert(Bits<W>::ones().value() == m);
      Bits<W> c; c.setWord(0, y); assert(c.value() == by);
      Bits<W> d{x}; assert(d.value() == ax);
      assert(mux(Bits<1>(it & 1), a, b).value() == ((it & 1) ? ax : by));
      ++n;
    }
  }
};
template <unsigned... Ws> void all(std::mt19937_64 &r, long &n) { (T<Ws>::run(r, n), ...); }

int main() {
  std::mt19937_64 rng(7); long n = 0;
  all<1,2,3,4,5,6,7,8,9,12,16,31,32,33,63,64>(rng, n);
  printf("bits ok (%ld cases), sizeof(Wire<1>)=%zu sizeof(Wire<9>)=%zu\n", n, sizeof(Wire<1>), sizeof(Wire<9>));

  // ---- RegLoop with mixed narrow / wide lanes
  Wire<1> rst(0), en(1);
  Wire<3> q3, d3(5), i3(2);
  Wire<64> q64, d64(0xDEADBEEFull), i64(7);
  Wire<8> q8, d8(200), i8(1);
  Wire<70> q70, d70{0x1111, 0x2f}, i70{9, 1};
  RegLoop loop;
  loop.add_lanes({{q3.data(), d3.data(), &rst, &en, i3.data(), 1u},
                  {q64.data(), d64.data(), &rst, &en, i64.data(), 1u},
                  {q8.data(), d8.data(), &rst, &en, i8.data(), 1u},
                  {q70.data(), d70.data(), &rst, &en, i70.data(), 2u}});
  loop.compute(false); loop.commit();
  loop.compute(true);
  auto &dirty = loop.commit();
  assert(q3.value() == 5 && q64.value() == 0xDEADBEEFull && q8.value() == 200);
  assert(q70.word(0) == 0x1111 && q70.word(1) == 0x2f);
  assert(dirty[0] == 0xF);
  dirty[0] = 0;
  // second edge with same d: nothing changes
  loop.compute(false); loop.commit();
  loop.compute(true); auto &d2 = loop.commit();
  assert(d2[0] == 0);
  // reset edge loads init
  rst = Wire<1>(1);
  loop.compute(false); loop.commit(); loop.compute(true); auto &d3b = loop.commit();
  assert(q3.value() == 2 && q8.value() == 1 && q64.value() == 7 && q70.word(0) == 9 && q70.word(1) == 1);
  assert(d3b[0] == 0xF); d3b[0] = 0;
  // direct_commit path
  rst = Wire<1>(0); d3 = Wire<3>(6); d8 = Wire<8>(0x42);
  auto &dc = loop.direct_commit();
  assert(q3.value() == 6 && q8.value() == 0x42 && (dc[0] & 5) == 5);
  dc[0] = 0;
  // fused single-lane narrow
  Wire<2> fq, fd(3), fi(0); RegLoop one;
  one.add_lanes({{fq.data(), fd.data(), &rst, &en, fi.data(), 1u}});
  auto &dco = one.direct_commit(); assert(fq.value() == 3 && dco[0] == 1);

  // ---- DelayLoop narrow + wide lanes, depth 3
  Wire<1> drst(0), den(1);
  Wire<4> dq4, dd4(0), di4(0); Wire<65> dq65, dd65{0, 0}, di65{0, 0};
  DelayLoop dl;
  dl.add_lanes({{dq4.data(), dd4.data(), &drst, &den, di4.data(), 3u, 1u},
                {dq65.data(), dd65.data(), &drst, &den, di65.data(), 3u, 2u}});
  for (unsigned t = 1; t <= 8; ++t) {
    dd4 = Wire<4>(t); dd65 = Wire<65>{t, t & 1};
    dl.compute(false); dl.commit(); dl.compute(true); dl.commit();
    if (t > 3) {
      assert(dq4.value() == t - 2 || dq4.value() == t - 3);
    }
    auto tap4 = dl.lane_tap<4>(0, 1); auto tap65 = dl.lane_tap<65>(1, 1);
    assert(tap4.value() == t && tap65.word(0) == t && tap65.word(1) == (t & 1));
    auto nx = dl.lane_tap_next<4>(0, 1); (void)nx;
    auto *qn = reinterpret_cast<Wire<4> *>(dl.lane_qnext_raw(0)); (void)qn;
  }
  printf("loops ok dq4=%llu\n", (unsigned long long)dq4.value());

  // ---- InputFingerprint
  Wire<5> a5(3); Wire<80> a80{1, 2};
  InputFingerprint<5, 80> fp(a5, a80);
  assert(!fp.changed()); a5 = Wire<5>(4); assert(fp.check_and_capture()); assert(!fp.changed());
  a80 = Wire<80>{1, 3}; assert(fp.changed());
  puts("fingerprint ok");
  return 0;
}
