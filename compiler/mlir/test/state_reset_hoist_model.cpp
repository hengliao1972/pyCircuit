#include MODEL_HEADER

#include <array>
#include <cassert>
#include <cstdint>
#include <iostream>

using Model = pyc::gen::state_reset_hoist;

namespace {

constexpr unsigned kCycles = 320;

struct Ref {
  std::uint8_t q_f1 = 0, q_f2 = 0, q_comb = 0, q_const = 0, q_port = 0,
                  q_comb_en = 0;
  std::uint8_t q_phased = 0, q_phased2 = 0;
  bool qb = false;
  std::array<std::uint8_t, 4> da{};
  std::array<std::uint8_t, 4> db{};

  void edge(bool rA, bool rB, bool en, bool en2, bool sel, std::uint8_t a,
            std::uint8_t b) {
    const bool oldQb = qb;
    const std::uint8_t dSum = static_cast<std::uint8_t>(a + b);
    const std::uint8_t dXor = static_cast<std::uint8_t>(a ^ b);
    const bool enComb = en && sel;
    auto upd = [](std::uint8_t &q, bool rst, bool e, std::uint8_t d) {
      if (rst)
        q = 0;
      else if (e)
        q = d;
    };
    upd(q_f1, rA, en, dSum);
    upd(q_f2, rB, en2, dXor);
    upd(q_comb, rA, true, dSum);
    upd(q_const, rA, true, 7);
    upd(q_port, rA, true, a);
    upd(q_comb_en, rA, enComb, dSum);
    upd(q_phased, rA, oldQb, a);
    upd(q_phased2, rB, oldQb, dSum);
    if (rA)
      qb = false;
    else
      qb = sel;
    if (rA) {
      da.fill(0);
    } else {
      da[3] = da[2];
      da[2] = da[1];
      da[1] = da[0];
      da[0] = a;
    }
    if (rB) {
      db.fill(0);
    } else {
      db[3] = db[2];
      db[2] = db[1];
      db[1] = db[0];
      db[0] = b;
    }
  }
};

std::uint64_t run(bool initialReset) {
  Model model;
  Ref ref;
  std::uint64_t checksum = 0x9e3779b97f4a7c15ULL;
  for (unsigned cycle = 0; cycle < kCycles; ++cycle) {
    const bool rA = (initialReset && cycle < 2) ||
                    (cycle >= 20 && cycle < 23) ||
                    (cycle >= 190 && cycle < 205) || cycle == 250 ||
                    cycle == 251;
    const bool rB = (initialReset && cycle < 3) ||
                    (cycle >= 40 && cycle < 42) ||
                    (cycle >= 200 && cycle < 204) || cycle == 250 ||
                    cycle == 251;
    const bool en = cycle % 9 != 4 && cycle % 9 != 5;
    const bool en2 = cycle % 7 != 3;
    const bool sel = cycle % 3 == 1;
    const bool quiet = (cycle >= 185 && cycle < 215) ||
                       (cycle >= 280 && cycle < 300);
    const std::uint8_t a =
        quiet ? 0x21 : static_cast<std::uint8_t>(cycle * 37 + 11);
    const std::uint8_t b =
        quiet ? 0x07 : static_cast<std::uint8_t>(cycle * 91 + 7);
    model.rst = pyc::cpp::Wire<1>(rA ? 1 : 0);
    model.rst2 = pyc::cpp::Wire<1>(rB ? 1 : 0);
    model.en = pyc::cpp::Wire<1>(en ? 1 : 0);
    model.en2 = pyc::cpp::Wire<1>(en2 ? 1 : 0);
    model.sel = pyc::cpp::Wire<1>(sel ? 1 : 0);
    model.a = pyc::cpp::Wire<8>(a);
    model.b = pyc::cpp::Wire<8>(b);
    model.step();

    ref.edge(rA, rB, en, en2, sel, a, b);
    assert(model.q_f1.value() == ref.q_f1);
    assert(model.q_f2.value() == ref.q_f2);
    assert(model.q_comb.value() == ref.q_comb);
    assert(model.q_const.value() == ref.q_const);
    assert(model.q_port.value() == ref.q_port);
    assert(model.q_comb_en.value() == ref.q_comb_en);
    assert((model.qb.value() != 0) == ref.qb);
    assert(model.q_phased.value() == ref.q_phased);
    assert(model.q_phased2.value() == ref.q_phased2);
    assert(model.o_f1.value() == static_cast<std::uint8_t>(ref.q_f1 ^ a));
    assert(model.o_f2.value() == static_cast<std::uint8_t>(ref.q_f2 ^ b));
    assert(model.o_comb.value() == static_cast<std::uint8_t>(ref.q_comb ^ a));
    assert(model.o_const.value() ==
           static_cast<std::uint8_t>(ref.q_const + a));
    assert(model.o_port.value() == static_cast<std::uint8_t>(ref.q_port ^ b));
    assert(model.o_comb_en.value() ==
           static_cast<std::uint8_t>(ref.q_comb_en + a));
    assert(model.o_phased.value() ==
           static_cast<std::uint8_t>(ref.q_phased + b));
    assert(model.o_phased2.value() ==
           static_cast<std::uint8_t>(ref.q_phased2 ^ a));
    assert(model.da_tap.value() == ref.da[1]);
    assert(model.da3.value() == ref.da[3]);
    assert(model.db_tap.value() == ref.db[1]);
    assert(model.db3.value() == ref.db[3]);
    checksum ^= ref.q_f1 + 0x9e3779b97f4a7c15ULL + (checksum << 6) +
                (checksum >> 2);
    checksum ^= ref.q_f2 + 0x517cc1b727220a95ULL + (checksum << 6) +
                (checksum >> 2);
    checksum ^= ref.q_phased + ref.q_phased2 + (ref.qb ? 1u : 0u) +
                (checksum << 6) + (checksum >> 2);
    checksum ^= ref.da[3] + (ref.db[3] << 8) + (checksum << 6) +
                (checksum >> 2);
  }
  return checksum;
}

}  // namespace

int main() {
  const std::uint64_t withReset = run(true);
  const std::uint64_t fastFirst = run(false);
  std::cout << "cycles=" << 2 * kCycles << " checksum=" << withReset
            << " fast_first=" << fastFirst << "\n";
  return 0;
}
