#include MODEL_HEADER

#include <array>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <iostream>

#include <cpp/pyc_probe_registry.hpp>

using Model = pyc::gen::state_fused_pending;

namespace {

constexpr unsigned kBank = 59;
constexpr unsigned kCycles = 513;
constexpr unsigned kNamed = 12;
constexpr unsigned kProbes = kNamed + kBank;
constexpr unsigned kNever = ~0u;

const char *const kPaths[kProbes] = {
    "dut:q_port", "dut:q_port2", "dut:q_p3", "dut:q_p4", "dut:q_comb",
    "dut:q_one", "dut:q_zero", "dut:q_const", "dut:q_r2", "dut:q_wide",
    "dut:qb", "dut:q_phased",
    "dut:q_0", "dut:q_1", "dut:q_2", "dut:q_3", "dut:q_4", "dut:q_5",
    "dut:q_6", "dut:q_7", "dut:q_8", "dut:q_9", "dut:q_10", "dut:q_11",
    "dut:q_12", "dut:q_13", "dut:q_14", "dut:q_15", "dut:q_16", "dut:q_17",
    "dut:q_18", "dut:q_19", "dut:q_20", "dut:q_21", "dut:q_22", "dut:q_23",
    "dut:q_24", "dut:q_25", "dut:q_26", "dut:q_27", "dut:q_28", "dut:q_29",
    "dut:q_30", "dut:q_31", "dut:q_32", "dut:q_33", "dut:q_34", "dut:q_35",
    "dut:q_36", "dut:q_37", "dut:q_38", "dut:q_39", "dut:q_40", "dut:q_41",
    "dut:q_42", "dut:q_43", "dut:q_44", "dut:q_45", "dut:q_46", "dut:q_47",
    "dut:q_48", "dut:q_49", "dut:q_50", "dut:q_51", "dut:q_52", "dut:q_53",
    "dut:q_54", "dut:q_55", "dut:q_56", "dut:q_57", "dut:q_58"};

// Independent software model of the fixture.
struct Ref {
  std::uint8_t q_port = 0, q_port2 = 0, q_p3 = 0, q_p4 = 9;
  std::uint8_t q_comb = 0, q_one = 0, q_zero = 0, q_const = 0, q_r2 = 0;
  std::uint8_t q_phased = 0;
  bool qb = false;
  std::uint64_t q_wide[2] = {0, 0};
  std::array<std::uint8_t, kBank> bank{};

  // Applies one rising edge and returns the enable the phased lane saw.
  bool edge(bool reset, bool reset2, bool en, bool en2, bool sel,
            std::uint8_t a, std::uint8_t b, const std::uint64_t *w,
            std::uint64_t ks) {
    const bool qbOld = qb;
    const std::uint8_t dPort = static_cast<std::uint8_t>(a ^ b);
    const std::uint8_t dSum = static_cast<std::uint8_t>(a + b);
    const std::uint8_t dOne = static_cast<std::uint8_t>(a - b);
    const bool enComb = en && sel;
    if (reset) {
      q_port = q_port2 = q_p3 = q_comb = q_one = q_zero = q_const = 0;
      q_p4 = 9;
      qb = false;
      q_phased = 0;
    } else {
      if (en) {
        q_port = dPort;
        q_port2 = dSum;
        q_p3 = dOne;
        q_p4 = dSum;
        q_const = 5;
      }
      if (enComb)
        q_comb = dSum;
      q_one = dOne;
      qb = sel;
      if (qbOld)
        q_phased = a;
    }
    for (unsigned k = 0; k < kBank; ++k) {
      if (k >= kBank - 2 ? reset2 : reset)
        bank[k] = 0;
      else if ((ks >> k) & 1)
        bank[k] = dPort;
    }
    if (reset2) {
      q_r2 = 0;
      q_wide[0] = q_wide[1] = 0;
    } else {
      if (en2)
        q_r2 = dPort;
      if (enComb) {
        q_wide[0] = w[0] ^ dSum;
        q_wide[1] = w[1];
      }
    }
    return qbOld;
  }
};

[[noreturn]] void flagMismatch(unsigned cycle, unsigned i, bool got,
                               bool exp) {
  std::fprintf(stderr, "write-intent mismatch cycle %u %s: got %d exp %d\n",
               cycle, kPaths[i], got ? 1 : 0, exp ? 1 : 0);
  std::abort();
}

// One simulation. Probes are bound before cycle `probeAt` (never when
// kNever); once bound, every register's write-intent flag is checked at each
// rising edge against the software model: staged after tick_sample, and still
// set after the transfer for lanes whose storage is read post-transfer.
std::uint64_t run(unsigned probeAt) {
    const pyc::cpp::Wire<8> Model::*const bankQ[kBank] = {
      &Model::q_0, &Model::q_1, &Model::q_2, &Model::q_3, &Model::q_4, &Model::q_5,
      &Model::q_6, &Model::q_7, &Model::q_8, &Model::q_9, &Model::q_10, &Model::q_11,
      &Model::q_12, &Model::q_13, &Model::q_14, &Model::q_15, &Model::q_16, &Model::q_17,
      &Model::q_18, &Model::q_19, &Model::q_20, &Model::q_21, &Model::q_22, &Model::q_23,
      &Model::q_24, &Model::q_25, &Model::q_26, &Model::q_27, &Model::q_28, &Model::q_29,
      &Model::q_30, &Model::q_31, &Model::q_32, &Model::q_33, &Model::q_34, &Model::q_35,
      &Model::q_36, &Model::q_37, &Model::q_38, &Model::q_39, &Model::q_40, &Model::q_41,
      &Model::q_42, &Model::q_43, &Model::q_44, &Model::q_45, &Model::q_46, &Model::q_47,
      &Model::q_48, &Model::q_49, &Model::q_50, &Model::q_51, &Model::q_52, &Model::q_53,
      &Model::q_54, &Model::q_55, &Model::q_56, &Model::q_57, &Model::q_58};
  Model model;
  pyc::cpp::ProbeRegistry probes;
  std::array<const pyc::cpp::ProbeRegistry::Entry *, kProbes> entry{};
  bool bound = false;
  Ref ref;
  std::uint64_t checksum = 0x9e3779b97f4a7c15ULL;
  std::uint64_t lcg = 0x2545F4914F6CDD1DULL;
  const auto mix = [&](std::uint64_t x) {
    checksum ^= x + 0x9e3779b97f4a7c15ULL + (checksum << 6) + (checksum >> 2);
  };
  for (unsigned cycle = 0; cycle < kCycles; ++cycle) {
    const bool reset = cycle < 2 || cycle == 113 || cycle == 114 ||
                       cycle == 310 || cycle == 311;
    const bool reset2 = cycle % 37 == 5 || cycle % 37 == 6;
    const bool en = cycle % 9 != 4 && cycle % 9 != 5;
    const bool en2 = cycle % 5 != 0;
    const bool sel = cycle % 3 == 1;
    // A quiet window: the inputs hold across reset 310/311, so the release
    // edge sees no data change and no enable change except the port enables.
    const bool quiet = cycle >= 300 && cycle < 330;
    const std::uint8_t a = quiet ? 0x21 : static_cast<std::uint8_t>(cycle * 37 + 11);
    const std::uint8_t b = quiet ? 0x07 : static_cast<std::uint8_t>(cycle * 91 + 7);
    lcg = lcg * 6364136223846793005ULL + 1442695040888963407ULL;
    const std::uint64_t w[2] = {lcg, (lcg >> 22) & 0x3Full};
    lcg = lcg * 6364136223846793005ULL + 1442695040888963407ULL;
    const std::uint64_t ks = lcg;

    const bool qbOld = ref.edge(reset, reset2, en, en2, sel, a, b, w, ks);
    bool expected[kProbes];
    const bool named[kNamed] = {
        reset || en, reset || en, reset || en, reset || en,
        reset || (en && sel), true, reset, reset || en,
        reset2 || en2, reset2 || (en && sel), true, reset || qbOld,
    };
    for (unsigned i = 0; i < kNamed; ++i)
      expected[i] = named[i];
    for (unsigned k = 0; k < kBank; ++k)
      expected[kNamed + k] =
          (k >= kBank - 2 ? reset2 : reset) || ((ks >> k) & 1) != 0;

    if (cycle == probeAt) {
      model.pyc_register_probes(probes, "dut");
      for (unsigned i = 0; i < kProbes; ++i) {
        entry[i] = probes.findByPath(kPaths[i]);
        assert(entry[i] != nullptr && entry[i]->write_valid != nullptr);
      }
      bound = true;
    }

    model.rst = pyc::cpp::Wire<1>(reset ? 1 : 0);
    model.rst2 = pyc::cpp::Wire<1>(reset2 ? 1 : 0);
    model.en = pyc::cpp::Wire<1>(en ? 1 : 0);
    model.en2 = pyc::cpp::Wire<1>(en2 ? 1 : 0);
    model.sel = pyc::cpp::Wire<1>(sel ? 1 : 0);
    model.a = pyc::cpp::Wire<8>(a);
    model.b = pyc::cpp::Wire<8>(b);
    model.w = pyc::cpp::Wire<70>({w[0], w[1]});
    model.ks = pyc::cpp::Wire<64>(ks);
    model.clk = pyc::cpp::Wire<1>(0);
    model.eval();
    model.tick_sample();
    model.tick_commit();
    model.eval();
    model.clk = pyc::cpp::Wire<1>(1);
    model.eval();
    model.tick_sample();
    if (bound)
      for (unsigned i = 0; i < kProbes; ++i)
        if (*entry[i]->write_valid != expected[i])
          flagMismatch(cycle, i, *entry[i]->write_valid, expected[i]);
    model.tick_commit();
    model.eval();

    assert(model.q_port.value() == ref.q_port);
    assert(model.q_port2.value() == ref.q_port2);
    assert(model.q_p3.value() == ref.q_p3);
    assert(model.q_p4.value() == ref.q_p4);
    assert(model.q_comb.value() == ref.q_comb);
    assert(model.q_one.value() == ref.q_one);
    assert(model.q_zero.value() == ref.q_zero);
    assert(model.q_const.value() == ref.q_const);
    assert(model.q_r2.value() == ref.q_r2);
    assert(model.qb.value() == (ref.qb ? 1 : 0));
    assert(model.q_phased.value() == ref.q_phased);
    assert(model.q_wide.word(0) == ref.q_wide[0]);
    assert(model.q_wide.word(1) == ref.q_wide[1]);
    mix(model.q_wide.word(0));
    mix(model.q_wide.word(1));
    std::uint8_t ob = 0;
    for (unsigned k = 0; k < kBank; ++k) {
      assert((model.*bankQ[k]).value() == ref.bank[k]);
      mix(ref.bank[k] + k);
      ob = static_cast<std::uint8_t>(ob ^ ref.bank[k]);
    }
    // Comb outputs over the state: a missed or spurious commit also shows up
    // here through the change-driven wake of these results.
    assert(model.o0.value() == static_cast<std::uint8_t>(ref.q_port ^ ref.q_port2));
    assert(model.o1.value() == static_cast<std::uint8_t>(ref.q_comb + a));
    assert(model.o2.value() == static_cast<std::uint8_t>(ref.q_one + (ref.qb ? 1 : 0)));
    assert(model.o3.value() == static_cast<std::uint8_t>(ref.q_zero ^ ref.q_const));
    assert(model.o4.value() == static_cast<std::uint8_t>(ref.q_r2 ^ a));
    assert(model.o5.value() == static_cast<std::uint8_t>(static_cast<std::uint8_t>(ref.q_wide[0]) ^ a));
    assert(model.o6.value() == static_cast<std::uint8_t>(ref.q_phased + b));
    assert(model.ob.value() == ob);
    mix(model.o0.value() + model.o2.value() * 256 + model.o4.value() * 65536 +
        model.ob.value() * 16777216);
    if (!bound)
      continue;
    for (unsigned i = 0; i < kProbes; ++i)
      if (entry[i]->write_post_transfer && *entry[i]->write_valid != expected[i])
        flagMismatch(cycle, i, *entry[i]->write_valid, expected[i]);
  }
  return checksum;
}

}  // namespace

int main() {
  const std::uint64_t plain = run(kNever);
  const std::uint64_t probed = run(0);
  const std::uint64_t lateBound = run(100);
  assert(plain == probed && probed == lateBound);
  std::cout << "cycles=" << 3 * kCycles << " checksum=" << plain << "\n";
  return 0;
}
