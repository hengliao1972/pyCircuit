// direct_commit_marked() contract: the caller marks the lanes whose next value
// changed, and the edge handler forces a full walk in the three situations where a lane
// can change with no comb activity at all -- first edge, reset, and an en 0->1
// transition. These cases pin that contract.
#include <cstdint>
#include <algorithm>
#include <random>
#include <cstdio>
#include <initializer_list>
#include <array>
#include <utility>
#include <vector>

#include "pyc_primitives.hpp"
#include "pyc_bits.hpp"
#include "pyc_state_loop.hpp"

using namespace pyc::cpp;

namespace {

constexpr unsigned kLanes = 130;  // crosses the 64-lane bitmap boundary
constexpr std::uint64_t kSeed = 0x2000;

int failures = 0;

void check(bool ok, const char *what) {
  if (!ok) {
    std::printf("FAIL: %s\n", what);
    ++failures;
  }
}

struct Fixture {
  std::vector<std::uint64_t> q, d, init;
  Wire<1> rst{0}, en{1};
  RegLoop loop;

  Fixture() {
    q.assign(kLanes, 0);
    d.assign(kLanes, 0);
    init.assign(kLanes, 0);
    for (unsigned i = 0; i < kLanes; ++i) {
      d[i] = kSeed + i;
      init[i] = 0x1000 + i;
    }
    loop.add_lanes(std::initializer_list<RegLoop::Lane>{});
    for (unsigned i = 0; i < kLanes; ++i)
      loop.add_lanes({{&q[i], &d[i], &rst, &en, &init[i], 1u}});
  }

  std::vector<std::uint64_t> marks(std::initializer_list<unsigned> lanes) const {
    std::vector<std::uint64_t> m((kLanes + 63) / 64, 0);
    for (unsigned lane : lanes)
      m[lane >> 6] |= std::uint64_t{1} << (lane & 63);
    return m;
  }

  // Marks carry real lane bits only (the emitter's full fill covers the last
  // word with the lane tail mask instead of ~0), so full_marks() mirrors that
  // shape and the walk needs no bounds check.
  std::vector<std::uint64_t> full_marks() const {
    std::vector<std::uint64_t> m((kLanes + 63) / 64, ~std::uint64_t{0});
    const unsigned tail = kLanes - ((kLanes + 63) / 64 - 1) * 64u;
    m.back() = (std::uint64_t{1} << tail) - 1;
    return m;
  }

  std::vector<std::uint64_t> no_marks() const {
    return std::vector<std::uint64_t>((kLanes + 63) / 64, 0);
  }
};

}  // namespace

int main() {
  // (1) first edge: an empty mark set publishes nothing, a full set publishes
  //     every lane from its data input.
  {
    Fixture f;
    std::vector<std::uint64_t> empty = f.no_marks();
    f.loop.direct_commit_marked(empty.data(), empty.size());
    check(f.q[0] == 0 && f.q[kLanes - 1] == 0,
          "empty mark set must not publish on the first edge");
    std::vector<std::uint64_t> full = f.full_marks();
    f.loop.direct_commit_marked(full.data(), full.size());
    check(f.q[0] == kSeed && f.q[kLanes - 1] == kSeed + kLanes - 1,
          "full mark set publishes every lane from d");
  }

  // (2) reset: r=1 samples init, and the mark set still decides coverage.
  {
    Fixture f;
    std::vector<std::uint64_t> full = f.full_marks();
    f.loop.direct_commit_marked(full.data(), full.size());
    check(f.q[3] == kSeed + 3, "data publish before reset");
    f.rst = Wire<1>(1);
    std::vector<std::uint64_t> empty = f.no_marks();
    f.loop.direct_commit_marked(empty.data(), empty.size());
    check(f.q[3] == kSeed + 3, "reset edge with empty marks keeps q");
    f.loop.direct_commit_marked(full.data(), full.size());
    check(f.q[3] == 0x1003, "reset edge with full marks publishes init");
  }

  // (3) en 0->1: an edge that does not publish leaves q stale, so the next edge
  //     must fall back to a full walk.
  {
    Fixture f;
    std::vector<std::uint64_t> full = f.full_marks();
    f.loop.direct_commit_marked(full.data(), full.size());
    f.en = Wire<1>(0);
    f.loop.direct_commit();
    check(f.q[7] == kSeed + 7, "en=0 edge does not publish");
    f.en = Wire<1>(1);
    f.d[7] = 0x4444;
    std::vector<std::uint64_t> empty = f.no_marks();
    f.loop.direct_commit_marked(empty.data(), empty.size());
    check(f.q[7] == kSeed + 7,
          "marked walk after en 0->1 with empty marks leaves q stale");
    f.loop.direct_commit_marked(full.data(), full.size());
    check(f.q[7] == 0x4444, "full walk after en 0->1 publishes the new d");
  }

  // (4) tail-word shape: marks covering only the lanes of the last (partial)
  //     word publish exactly those lanes -- the last mark word holds a tail
  //     mask (real lane bits), mirroring the emitter's full fill.
  {
    Fixture f;
    f.d[128] = 0x5A5A;
    f.d[129] = 0xA5A5;
    std::vector<std::uint64_t> tail = f.marks({128, 129});
    f.loop.direct_commit_marked(tail.data(), tail.size());
    check(f.q[128] == 0x5A5A && f.q[129] == 0xA5A5 && f.q[127] == 0,
          "tail-lane-only marks publish exactly the last two lanes");
  }

  // (5) visit bit: the generated walk hands the loop its pending word bit and
  // clears it. A loop nobody probes leaves the bit clear; a loop with a bound
  // lane re-arms it after every commit, and the first binding arms it.
  {
    struct Comb {
      std::uint64_t words[4] = {};
      void markWordUnchecked(unsigned w, std::uint64_t m) { words[w] |= m; }
    } comb;
    Fixture f;
    std::vector<std::uint64_t> marks((kLanes + 63) / 64, 0);
    const std::array<unsigned, kLanes + 1> offs{};
    const std::pair<unsigned, std::uint64_t> entries[1] = {{0u, 1ull}};
    std::uint64_t pending = 1ull;
    f.loop.set_fused_commit(marks.data(), nullptr, 0, offs.data(), entries,
                            3u, 0x3ull, &pending, 1ull);
    pending = 0ull;  // the walk clears the bit before the visit
    f.loop.fused_commit(comb);
    check(f.q[0] == kSeed && f.q[kLanes - 1] == kSeed + kLanes - 1 &&
              pending == 0,
          "first visit commits every lane and leaves the bit clear");
    f.d[0] = 0x4444;
    marks[0] = 1;
    pending = 0ull;
    f.loop.fused_commit(comb);
    check(f.q[0] == 0x4444 && f.q[1] == kSeed + 1 && pending == 0,
          "marked visit publishes the marked lane only");
    bool *flag = f.loop.lane_pending(0);
    check(pending == 1ull, "first lane_pending() binding arms the bit");
    for (unsigned edge = 0; edge < 4; ++edge) {
      const bool go = (edge % 2) == 0;
      f.en = Wire<1>(go ? 1u : 0u);
      pending = 0ull;
      f.loop.fused_commit(comb);
      check(pending == 1ull && *flag == go,
            "probe-bound loop re-arms its bit and keeps the flag current");
    }
  }

  // (6) one-lane fused_commit(): under the emitter's arming contract (a lane
  //     is marked when its next value publishes a change; a loop is visited
  //     when its next value, rst or en may have changed) the inline path
  //     matches the per-object register, fanout marks and visit bit included.
  for (unsigned variant = 0; variant < 8; ++variant) {
    const bool fanout = (variant & 1u) != 0;
    const bool always = (variant & 2u) != 0;
    const bool probe = (variant & 4u) != 0;
    struct Comb {
      std::uint64_t words[64] = {};
      void markWordUnchecked(unsigned w, std::uint64_t m) { words[w] |= m; }
    } comb;
    std::mt19937_64 rng(0x1BADB002u + variant);
    Wire<1> clk{0}, rst{0}, en{1};
    Wire<128> q{0}, qRef{0}, d{5}, init{9};
    pycReg<128> ref(clk, rst, en, d, init, qRef);
    RegLoop loop;
    loop.add_lanes({{q.data(), d.data(), &rst, &en, init.data(), 2u}});
    std::uint64_t marks = 0, pending = 0;
    const std::array<unsigned, 2> offs{{0u, 3u}};
    const std::pair<unsigned, std::uint64_t> entries[3] = {
        {0u, 0x800000ull}, {49u, 0x20000000000ull}, {49u, 0x1ull}};
    const std::pair<unsigned, std::uint64_t> alwaysEntry[1] = {{0u, 1ull}};
    if (fanout)
      loop.set_fused_commit(&marks, alwaysEntry, always ? 1u : 0u, offs.data(),
                            entries, 1u, 1ull, &pending, 1ull);
    else
      loop.set_fused_commit(&marks, nullptr, 0u, nullptr, nullptr, 1u, 0x0ull,
                            &pending, 1ull);
    bool *flag = probe ? loop.lane_pending(0) : nullptr;
    bool prev = false, visited = false, rstSeen = false, enSeen = true;
    Wire<128> dAtVisit{5};
    for (unsigned c = 0; c < 4000; ++c) {
      const bool now = (c % 5) != 2;
      clk = Wire<1>{now ? 1u : 0u};
      rst = Wire<1>{(c % 23) == 5 ? 1u : 0u};
      en = Wire<1>{(c % 7) == 3 ? 0u : 1u};
      if (rng() % 2 == 0)
        d = Wire<128>{rng()};
      comb = Comb{};
      const bool rise = now && !prev;
      prev = now;
      ref.tick_sample();
      const bool changed = ref.tick_commit();
      if (rise) {
        const bool dArms = d != dAtVisit;
        const bool ctlArms =
            rst.toBool() || rstSeen || (en.toBool() != enSeen);
        if (!visited || always || ctlArms || dArms || (pending & 1ull)) {
          rstSeen = rst.toBool();
          enSeen = en.toBool();
          marks = (fanout && !always && dArms) ? 1ull : 0ull;
          pending = 0;
          loop.fused_commit(comb);
          check(pending == ((probe && fanout) ? 1ull : 0ull),
                "one-lane visit leaves the visit bit as the contract says");
          if (probe)
            check(*flag == (rst.toBool() | en.toBool()),
                  "one-lane visit keeps the bound flag current");
          dAtVisit = d;
          visited = true;
        }
      }
      check(!(q != qRef), "one-lane fused loop tracks the per-object register");
      Comb expected;
      if (fanout && changed)
        for (const auto &e : entries)
          expected.markWordUnchecked(e.first, e.second);
      for (unsigned w = 0; w < 64; ++w)
        check(comb.words[w] == expected.words[w],
              "one-lane fused visit marks exactly a change of q");
    }
  }

  // (7) multi-lane fused_commit(): under the same arming contract as (6), with
  //     mixed lane widths, always-marked lanes and bound lanes, the walk
  //     matches a per-lane reference for the values, the fanout marks and the
  //     visit bit.
  for (unsigned variant = 0; variant < 8; ++variant) {
    const bool fanout = (variant & 1u) != 0;
    const bool always = (variant & 2u) != 0;
    const bool probe = (variant & 4u) != 0;
    struct Comb {
      std::uint64_t words[8] = {};
      void markWordUnchecked(unsigned w, std::uint64_t m) { words[w] |= m; }
    } comb;
    constexpr unsigned kMulti = 150, kMaxWords = 3;
    const unsigned markWords = (kMulti + 63) / 64;
    const std::uint64_t valid = (std::uint64_t{1} << (kMulti % 64)) - 1;
    std::mt19937_64 rng(0x5EEDBEEFu + variant);
    Wire<1> rst{0}, en{1};
    std::vector<RegLoop::Lane> lanes(kMulti);
    std::vector<std::uint64_t> q(kMulti * kMaxWords, 0),
        d(kMulti * kMaxWords, 7), init(kMulti * kMaxWords, 9),
        qRef(kMulti * kMaxWords, 0), dAtVisit(kMulti * kMaxWords, 7);
    std::vector<unsigned> width(kMulti), offset(kMulti + 1, 0);
    std::vector<char> alwaysLane(kMulti, 0);
    std::vector<std::pair<unsigned, std::uint64_t>> entries, alwaysEntries;
    std::array<unsigned, kMulti + 1> offsets{};
    for (unsigned i = 0; i < kMulti; ++i) {
      width[i] = (i % 11 == 0) ? 3u : (i % 5 == 0) ? 2u : 1u;
      offset[i + 1] = offset[i] + width[i];
      lanes[i] = RegLoop::Lane{&q[offset[i]], &d[offset[i]], &rst, &en,
                               &init[offset[i]], width[i]};
      offsets[i] = static_cast<unsigned>(entries.size());
      for (unsigned k = 0, n = (i % 4 == 0) ? 0u : (i % 3) + 1u; k < n; ++k)
        entries.push_back({(i * 7u + k) % 8u,
                           std::uint64_t{1} << ((i + 5u * k) % 64u)});
      alwaysLane[i] = (i % 13 == 5);
      if (alwaysLane[i])
        alwaysEntries.push_back({i >> 6, std::uint64_t{1} << (i & 63u)});
    }
    offsets[kMulti] = static_cast<unsigned>(entries.size());
    RegLoop loop;
    for (const RegLoop::Lane &lane : lanes)
      loop.add_lanes({lane});
    std::vector<std::uint64_t> marks(markWords, 0);
    std::uint64_t pending = 0;
    if (fanout)
      loop.set_fused_commit(marks.data(), alwaysEntries.data(),
                            always ? static_cast<unsigned>(alwaysEntries.size())
                                   : 0u,
                            offsets.data(), entries.data(), markWords, valid,
                            &pending, 1ull);
    else
      loop.set_fused_commit(marks.data(), nullptr, 0u, nullptr, nullptr,
                            markWords, 0x0ull, &pending, 1ull);
    bool *flags[3] = {};
    if (probe)
      for (unsigned k = 0; k < 3; ++k)
        flags[k] = loop.lane_pending(k * 61u);
    bool prev = false, visited = false, stale = true, rstSeen = false,
         enSeen = true;
    for (unsigned c = 0; c < 6000; ++c) {
      const bool now = (c % 5) != 2;
      rst = Wire<1>{(c % 23) == 5 ? 1u : 0u};
      en = Wire<1>{(c % 7) == 3 ? 0u : 1u};
      // Publish points: a lane whose next value moved since the last visit
      // is marked and arms the visit bit; a spurious mark is legal too.
      bool armed = false;
      for (unsigned i = 0; i < kMulti; ++i) {
        if (rng() % 3 == 0)
          for (unsigned w = 0; w < width[i]; ++w)
            d[offset[i] + w] = rng();
        bool moved = false;
        for (unsigned w = 0; w < width[i]; ++w)
          moved |= d[offset[i] + w] != dAtVisit[offset[i] + w];
        if (moved && fanout && !alwaysLane[i]) {
          marks[i >> 6] |= std::uint64_t{1} << (i & 63u);
          armed = true;
        }
      }
      if (fanout && rng() % 7 == 0) {
        const unsigned j = static_cast<unsigned>(rng() % kMulti);
        if (!alwaysLane[j])
          marks[j >> 6] |= std::uint64_t{1} << (j & 63u);
      }
      if (armed)
        pending = 1ull;
      comb = Comb{};
      const bool rise = now && !prev;
      prev = now;
      if (!rise)
        continue;
      const bool go = rst.toBool() | en.toBool();
      if (visited && !(always || rst.toBool() || rstSeen ||
                       (en.toBool() != enSeen) || (pending & 1ull)))
        continue;
      rstSeen = rst.toBool();
      enSeen = en.toBool();
      Comb expected;
      if (go) {
        for (unsigned i = 0; i < kMulti; ++i) {
          const bool selected = !fanout || stale || rst.toBool() ||
                                (always && alwaysLane[i]) ||
                                ((marks[i >> 6] >> (i & 63u)) & 1u);
          if (!selected)
            continue;
          bool changed = false;
          for (unsigned w = 0; w < width[i]; ++w) {
            const std::uint64_t v =
                rst.toBool() ? init[offset[i] + w] : d[offset[i] + w];
            changed |= qRef[offset[i] + w] != v;
            qRef[offset[i] + w] = v;
          }
          if (changed && fanout)
            for (unsigned k = offsets[i]; k != offsets[i + 1]; ++k)
              expected.markWordUnchecked(entries[k].first, entries[k].second);
        }
      }
      const bool fullAfter = !go || rst.toBool();
      dAtVisit = d;
      pending = 0ull;
      loop.fused_commit(comb);
      stale = fullAfter;
      visited = true;
      check(q == qRef, "multi-lane fused loop tracks the per-lane reference");
      for (unsigned w = 0; w < 8; ++w)
        check(comb.words[w] == expected.words[w],
              "multi-lane fused visit marks exactly the lanes whose q changed");
      check(std::all_of(marks.begin(), marks.end(),
                        [](std::uint64_t m) { return m == 0; }),
            "multi-lane visit consumes the lane marks");
      check(pending == ((probe && fanout) ? 1ull : 0ull),
            "multi-lane visit leaves the visit bit as the contract says");
      if (probe)
        for (const bool *flag : flags)
          check(*flag == go, "multi-lane visit keeps the bound flags current");
    }
  }

  if (failures == 0) {
    std::printf("lane-mark walk: all checks passed\n");
    return 0;
  }
  std::printf("lane-mark walk: %d check(s) failed\n", failures);
  return 1;
}
