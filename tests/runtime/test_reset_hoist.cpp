// Reset slow-path equivalence: the emitter hoists one reset check per reset
// signal and calls the reset/fast loop verbs. Verify those verbs (fused
// single/multi lane, phased, delay, two reset signals, stale release, write-
// intent flags) against the per-object primitives under identical stimuli.
#include <cstdint>
#include <cstdio>
#include <random>
#include <vector>

#include "pyc_bits.hpp"
#include "pyc_primitives.hpp"
#include "pyc_state_loop.hpp"

using namespace pyc::cpp;

namespace {

constexpr unsigned kPhasedA = 70;  // crosses the 64-lane dirty word boundary
constexpr unsigned kPhasedB = 20;
constexpr unsigned kFusedA = 16;
constexpr unsigned kNoFan = 4;
constexpr unsigned kDelayA = 8;
constexpr unsigned kDelayB = 5;
constexpr unsigned kCycles = 1200;

struct Comb {
  std::vector<std::uint64_t> words;
  explicit Comb(unsigned n) : words(n, 0) {}
  void markWordUnchecked(unsigned w, std::uint64_t m) { words[w] |= m; }
  void clear() {
    for (std::uint64_t &w : words)
      w = 0;
  }
};

bool bit(const std::vector<std::uint64_t> &map, unsigned i) {
  return (map[i >> 6] >> (i & 63)) & 1u;
}

}  // namespace

int main() {
  std::mt19937_64 rng(20261223);
  Wire<1> clk{0}, rstA{0}, rstB{0};

  // Phased loops: two reset signals, bound write-intent probes.
  std::vector<Wire<8>> dPA(kPhasedA), initPA(kPhasedA), qPA(kPhasedA),
      qRefPA(kPhasedA);
  std::vector<Wire<8>> dPB(kPhasedB), initPB(kPhasedB), qPB(kPhasedB),
      qRefPB(kPhasedB);
  std::vector<pycReg<8>> refPA, refPB;
  refPA.reserve(kPhasedA);
  refPB.reserve(kPhasedB);
  RegLoop loopPA, loopPB;
  for (unsigned i = 0; i < kPhasedA; ++i) {
    dPA[i] = Wire<8>{static_cast<std::uint8_t>(i * 7 + 3)};
    initPA[i] = Wire<8>{static_cast<std::uint8_t>(i + 1)};
    refPA.emplace_back(clk, rstA, dPA[i], initPA[i], qRefPA[i]);
    loopPA.add_lanes({{qPA[i].data(), dPA[i].data(), &rstA,
                       initPA[i].data(), 1u}});
  }
  for (unsigned i = 0; i < kPhasedB; ++i) {
    dPB[i] = Wire<8>{static_cast<std::uint8_t>(i * 5 + 9)};
    initPB[i] = Wire<8>{static_cast<std::uint8_t>(i + 2)};
    refPB.emplace_back(clk, rstB, dPB[i], initPB[i], qRefPB[i]);
    loopPB.add_lanes({{qPB[i].data(), dPB[i].data(), &rstB,
                       initPB[i].data(), 1u}});
  }
  bool *pPA0 = loopPA.lane_pending(0);
  bool *pPA69 = loopPA.lane_pending(69);
  bool *pPB0 = loopPB.lane_pending(0);

  // Fused loops: multi-lane with comb wake/always marks, single-lane, and a
  // loop without comb fanout (direct commit route).
  std::vector<Wire<8>> dFA(kFusedA), initFA(kFusedA), qFA(kFusedA),
      qRefFA(kFusedA);
  std::vector<pycReg<8>> refFA;
  refFA.reserve(kFusedA);
  RegLoop fusedA;
  for (unsigned i = 0; i < kFusedA; ++i) {
    dFA[i] = Wire<8>{static_cast<std::uint8_t>(i * 3 + 1)};
    initFA[i] = Wire<8>{static_cast<std::uint8_t>(i + 4)};
    refFA.emplace_back(clk, rstA, dFA[i], initFA[i], qRefFA[i]);
    fusedA.add_lanes({{qFA[i].data(), dFA[i].data(), &rstA,
                       initFA[i].data(), 1u}});
  }
  std::vector<unsigned> offsA(kFusedA + 1);
  std::vector<std::pair<unsigned, std::uint64_t>> entriesA(kFusedA);
  for (unsigned i = 0; i < kFusedA; ++i) {
    offsA[i] = i;
    entriesA[i] = {i % 2u, std::uint64_t{1} << (i / 2u)};
  }
  offsA[kFusedA] = kFusedA;
  std::vector<std::uint64_t> marksA(1, 0);
  std::vector<std::pair<unsigned, std::uint64_t>> alwaysA = {{0u, 0x1ull},
                                                             {0u, 0x20ull}};
  std::uint64_t pendingA = 0;
  fusedA.set_fused_commit(marksA.data(), alwaysA.data(), 2u, offsA.data(),
                          entriesA.data(), 1u, 0xFFFFull, &pendingA, 0x1ull);
  bool *pFA0 = fusedA.lane_pending(0);
  bool *pFA15 = fusedA.lane_pending(15);
  Comb combA(2);

  Wire<8> dFB{0x5A}, initFB{0x33}, qFB{0}, qRefFB{0};
  pycReg<8> refFB(clk, rstB, dFB, initFB, qRefFB);
  RegLoop fusedB;
  fusedB.add_lanes({{qFB.data(), dFB.data(), &rstB, initFB.data(), 1u}});
  std::vector<unsigned> offsB = {0u, 1u};
  std::vector<std::pair<unsigned, std::uint64_t>> entriesB = {{0u, 0x10ull}};
  std::vector<std::uint64_t> marksB(1, 0);
  std::uint64_t pendingB = 0;
  fusedB.set_fused_commit(marksB.data(), nullptr, 0u, offsB.data(),
                          entriesB.data(), 1u, 0x1ull, &pendingB, 0x2ull);
  bool *pFB0 = fusedB.lane_pending(0);
  Comb combB(1);

  std::vector<Wire<8>> dNF(kNoFan), initNF(kNoFan), qNF(kNoFan),
      qRefNF(kNoFan);
  std::vector<pycReg<8>> refNF;
  refNF.reserve(kNoFan);
  RegLoop noFan;
  for (unsigned i = 0; i < kNoFan; ++i) {
    dNF[i] = Wire<8>{static_cast<std::uint8_t>(i * 9 + 5)};
    initNF[i] = Wire<8>{static_cast<std::uint8_t>(i + 6)};
    refNF.emplace_back(clk, rstA, dNF[i], initNF[i], qRefNF[i]);
    noFan.add_lanes({{qNF[i].data(), dNF[i].data(), &rstA,
                      initNF[i].data(), 1u}});
  }
  std::vector<std::uint64_t> marksNF(1, 0);
  std::uint64_t pendingNF = 0;
  noFan.set_fused_commit(marksNF.data(), nullptr, 0u, nullptr, nullptr, 1u,
                         0x0ull, &pendingNF, 0x4ull);
  bool *pNF1 = noFan.lane_pending(1);

  // Delay loops sharing the same two reset controls.
  std::vector<Wire<8>> dDA(kDelayA), initDA(kDelayA), qDA(kDelayA),
      qRefDA(kDelayA);
  std::vector<Wire<8>> dDB(kDelayB), initDB(kDelayB), qDB(kDelayB),
      qRefDB(kDelayB);
  std::vector<pycDelayLine<8, 3>> refDA;
  std::vector<pycDelayLine<8, 4>> refDB;
  refDA.reserve(kDelayA);
  refDB.reserve(kDelayB);
  DelayLoop delayA, delayB;
  for (unsigned i = 0; i < kDelayA; ++i) {
    dDA[i] = Wire<8>{static_cast<std::uint8_t>(i * 11 + 1)};
    initDA[i] = Wire<8>{static_cast<std::uint8_t>(i + 3)};
    refDA.emplace_back(clk, rstA, dDA[i], initDA[i], qRefDA[i]);
    delayA.add_lanes({{qDA[i].data(), dDA[i].data(), &rstA,
                       initDA[i].data(), 3u, 1u}});
  }
  for (unsigned i = 0; i < kDelayB; ++i) {
    dDB[i] = Wire<8>{static_cast<std::uint8_t>(i * 12 + 2)};
    initDB[i] = Wire<8>{static_cast<std::uint8_t>(i + 5)};
    refDB.emplace_back(clk, rstB, dDB[i], initDB[i], qRefDB[i]);
    delayB.add_lanes({{qDB[i].data(), dDB[i].data(), &rstB,
                       initDB[i].data(), 4u, 1u}});
  }
  bool *pDA0 = delayA.lane_pending(0);
  bool *pDB4 = delayB.lane_pending(4);

  bool prevA = false;
  bool prevB = false;
  for (unsigned c = 0; c < kCycles; ++c) {

    // Both resets asserted together on some cycles, singly on others, held
    // across multiple edges, and released with the hold select low and high.
    const bool rA = (c < 2) || (c % 41 == 7) || (c % 41 == 8) ||
                     (c >= 500 && c < 520);
    const bool rB = (c < 3) || (c % 37 == 11) || (c >= 505 && c < 525);
    const bool eA = (c % 13) != 9 && (c % 13) != 10;
    const bool eB = (c % 11) != 5 && (c % 11) != 6;
    rstA = Wire<1>{rA ? 1u : 0u};
    rstB = Wire<1>{rB ? 1u : 0u};
    for (auto &w : dPA)
      if (rng() % 3 == 0)
        w = Wire<8>{static_cast<std::uint8_t>(rng() & 0xFFu)};
    for (auto &w : dPB)
      if (rng() % 3 == 0)
        w = Wire<8>{static_cast<std::uint8_t>(rng() & 0xFFu)};
    for (auto &w : dFA)
      if (rng() % 3 == 0)
        w = Wire<8>{static_cast<std::uint8_t>(rng() & 0xFFu)};
    if (rng() % 3 == 0)
      dFB = Wire<8>{static_cast<std::uint8_t>(rng() & 0xFFu)};
    for (auto &w : dNF)
      if (rng() % 3 == 0)
        w = Wire<8>{static_cast<std::uint8_t>(rng() & 0xFFu)};
    for (auto &w : dDA)
      if (rng() % 3 == 0)
        w = Wire<8>{static_cast<std::uint8_t>(rng() & 0xFFu)};
    for (auto &w : dDB)
      if (rng() % 3 == 0)
        w = Wire<8>{static_cast<std::uint8_t>(rng() & 0xFFu)};
    for (unsigned i = 0; i < kPhasedA; ++i)
      if (!eA)
        dPA[i] = Wire<8>{qPA[i].value()};
    for (unsigned i = 0; i < kPhasedB; ++i)
      if (!eB)
        dPB[i] = Wire<8>{qPB[i].value()};
    for (unsigned i = 0; i < kFusedA; ++i)
      if (!eA)
        dFA[i] = Wire<8>{qFA[i].value()};
    if (!eB)
      dFB = Wire<8>{qFB.value()};
    for (unsigned i = 0; i < kNoFan; ++i)
      if (!eA)
        dNF[i] = Wire<8>{qNF[i].value()};
    for (unsigned i = 0; i < kDelayA; ++i)
      if (!eA)
        dDA[i] = Wire<8>{qDA[i].value()};
    for (unsigned i = 0; i < kDelayB; ++i)
      if (!eB)
        dDB[i] = Wire<8>{qDB[i].value()};

    // Per-object references sample the same edge levels.
    for (auto &r : refPA) r.tick_sample();
    for (auto &r : refPB) r.tick_sample();
    for (auto &r : refFA) r.tick_sample();
    refFB.tick_sample();
    for (auto &r : refNF) r.tick_sample();
    for (auto &r : refDA) r.tick_sample();
    for (auto &r : refDB) r.tick_sample();

    if (rA) loopPA.compute_reset(true); else loopPA.compute_fast(true);
    if (rB) loopPB.compute_reset(true); else loopPB.compute_fast(true);
    if (rA) delayA.compute_reset(true); else delayA.compute_fast(true);
    if (rB) delayB.compute_reset(true); else delayB.compute_fast(true);

    // Fused walk dispatch: reset high resets the whole group; the release
    // edge runs fast with no lane marks so stale must publish every lane.
    combA.clear();
    if (rA) {
      fusedA.fused_commit_reset(combA);
    } else {
      if (!prevA) marksA[0] = 0xFFFFull;
      fusedA.fused_commit_fast(combA);
    }
    prevA = rA;
    combB.clear();
    if (rB) {
      fusedB.fused_commit_reset(combB);
    } else {
      if (!rB && !prevB) marksB[0] = 1u;
      fusedB.fused_commit_fast(combB);
    }
    prevB = rB;
    if (rA) noFan.fused_commit_reset(combA);
    else noFan.fused_commit_fast(combA);

    // Write-intent flags at the post-sample observation point.
    if (!*pPA0 || !*pPA69 || !*pPB0) {
      std::fprintf(stderr, "phased pending mismatch cycle %u\n", c);
      return 1;
    }
    if (!*pFA0 || !*pFA15 || !*pFB0 || !*pNF1) {
      std::fprintf(stderr, "fused pending mismatch cycle %u\n", c);
      return 1;
    }
    if (!*pDA0 || !*pDB4) {
      std::fprintf(stderr, "delay pending mismatch cycle %u\n", c);
      return 1;
    }

    // Delay tap_next / qNext expose the staged reset or enabled edge.
    for (unsigned i = 0; i < kDelayA; ++i) {
      for (unsigned d = 1; d <= 3; ++d)
        if (delayA.lane_tap_next<8>(i, d).value() !=
            refDA[i].tap_next(d).value()) {
          std::fprintf(stderr, "delayA tap_next mismatch c%u lane %u d%u\n",
                       c, i, d);
          return 1;
        }
      const auto *qn =
          reinterpret_cast<const Wire<8> *>(delayA.lane_qnext_raw(i));
      if (qn->value() != refDA[i].qNext.value()) {
        std::fprintf(stderr, "delayA qNext mismatch cycle %u\n", c);
        return 1;
      }
    }
    for (unsigned i = 0; i < kDelayB; ++i) {
      for (unsigned d = 1; d <= 4; ++d)
        if (delayB.lane_tap_next<8>(i, d).value() !=
            refDB[i].tap_next(d).value()) {
          std::fprintf(stderr, "delayB tap_next mismatch c%u lane %u d%u\n",
                       c, i, d);
          return 1;
        }
      const auto *qn =
          reinterpret_cast<const Wire<8> *>(delayB.lane_qnext_raw(i));
      if (qn->value() != refDB[i].qNext.value()) {
        std::fprintf(stderr, "delayB qNext mismatch cycle %u\n", c);
        return 1;
      }
    }

    // Commit phase.
    const std::vector<std::uint64_t> &dirtyPA = loopPA.commit();
    const std::vector<std::uint64_t> &dirtyPB = loopPB.commit();
    const auto dresA = delayA.commit();
    const auto dresB = delayB.commit();
    bool chPA[kPhasedA], chPB[kPhasedB], chFA[kFusedA];
    bool chFB = refFB.tick_commit();
    bool chNF[kNoFan];
    for (unsigned i = 0; i < kPhasedA; ++i) {
      chPA[i] = refPA[i].tick_commit();
      if (chPA[i] != bit(dirtyPA, i) ||
          qPA[i].value() != qRefPA[i].value()) {
        std::fprintf(stderr, "phasedA mismatch c%u lane %u\n", c, i);
        return 1;
      }
    }
    for (unsigned i = 0; i < kPhasedB; ++i) {
      chPB[i] = refPB[i].tick_commit();
      if (chPB[i] != bit(dirtyPB, i) ||
          qPB[i].value() != qRefPB[i].value()) {
        std::fprintf(stderr, "phasedB mismatch c%u lane %u\n", c, i);
        return 1;
      }
    }
    for (unsigned i = 0; i < kFusedA; ++i) {
      chFA[i] = refFA[i].tick_commit();
      if (qFA[i].value() != qRefFA[i].value()) {
        std::fprintf(stderr, "fusedA value mismatch c%u lane %u\n", c, i);
        return 1;
      }
    }
    if (qFB.value() != qRefFB.value()) {
      std::fprintf(stderr, "fusedB value mismatch cycle %u\n", c);
      return 1;
    }
    for (unsigned i = 0; i < kNoFan; ++i) {
      chNF[i] = refNF[i].tick_commit();
      (void)chNF[i];
      if (qNF[i].value() != qRefNF[i].value()) {
        std::fprintf(stderr, "noFan value mismatch c%u lane %u\n", c, i);
        return 1;
      }
    }
    std::uint64_t wantA[2] = {0, 0};
    for (unsigned i = 0; i < kFusedA; ++i)
      if (chFA[i])
        wantA[i % 2u] |= std::uint64_t{1} << (i / 2u);
    if (combA.words[0] != wantA[0] || combA.words[1] != wantA[1]) {
      std::fprintf(stderr, "fusedA wake mismatch cycle %u\n", c);
      return 1;
    }
    if (combB.words[0] != (chFB ? 0x10ull : 0ull)) {
      std::fprintf(stderr, "fusedB wake mismatch cycle %u\n", c);
      return 1;
    }
    if (marksB[0] != 0 || marksA[0] != 0) {
      std::fprintf(stderr, "fused marks not consumed cycle %u\n", c);
      return 1;
    }
    for (unsigned i = 0; i < kDelayA; ++i) {
      const bool adv = bit(dresA.advanced, i);
      const bool tail = bit(dresA.tailDirty, i);
      const bool refPend = refDA[i].has_pending();
      const bool refChanged = refDA[i].tick_commit();
      if (adv != refPend || tail != refChanged ||
          qDA[i].value() != qRefDA[i].value() ||
          delayA.lane_tap<8>(i, 2).value() != refDA[i].tap(2).value()) {
        std::fprintf(stderr, "delayA mismatch c%u lane %u\n", c, i);
        return 1;
      }
    }
    for (unsigned i = 0; i < kDelayB; ++i) {
      const bool adv = bit(dresB.advanced, i);
      const bool tail = bit(dresB.tailDirty, i);
      const bool refPend = refDB[i].has_pending();
      const bool refChanged = refDB[i].tick_commit();
      if (adv != refPend || tail != refChanged ||
          qDB[i].value() != qRefDB[i].value() ||
          delayB.lane_tap<8>(i, 3).value() != refDB[i].tap(3).value()) {
        std::fprintf(stderr, "delayB mismatch c%u lane %u\n", c, i);
        return 1;
      }
    }
    // Delay write-intent flags clear on commit.
    if (*pDA0 || *pDB4) {
      std::fprintf(stderr, "delay pending not cleared c%u\n", c);
      return 1;
    }
    // Phased and fused flags outlive commit on a rising edge.
    if (!*pPA0 || !*pFA0 || !*pFB0) {
      std::fprintf(stderr, "pending lost after commit cycle %u\n", c);
      return 1;
    }
    loopPA.clearDirty();
    loopPB.clearDirty();
  }

  std::printf("reset hoist runtime verified: %u cycles\n", kCycles);
  return 0;
}
