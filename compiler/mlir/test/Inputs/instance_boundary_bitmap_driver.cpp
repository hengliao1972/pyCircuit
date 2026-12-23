#include "instance_boundary_bitmap.cpp"

#include <cstdint>
#include <cstdio>

// Drives @BTop through reset and 96 rising + falling clock edges with a
// deterministic stimulus on every input, and prints one line:
//   "cycles=96 checksum=<hex>"
//
// The smoke script compiles this driver twice: once as generated (boundary
// protocol on) and once with -DPYC_DISABLE_INSTANCE_EVAL_CACHE (the child is
// re-evaluated on every eval(), no cache, no bitmap sweep). The two lines must
// be identical. Independently of that comparison, the driver checks the
// design's own semantics after every eval() against a software model:
//   oN = r ^ N for N < 71, o71 = 7, o72 = d ^ 1, o73 = r ^ 1 (the grandchild's
//   register sees the same clk/rst/d, so its register equals r), where r is
//   the register.
// Any mismatch prints SEMANTIC FAILURES and exits 1.
namespace {

using Dut = pyc::gen::BTop;

constexpr unsigned kOutputs = 74;
unsigned outputs[kOutputs];
// With two sibling instances (the parallel-parent fixture, compiled with
// -DPYC_TWO_INSTANCES) the top also returns the second instance's konst.
#ifdef PYC_TWO_INSTANCES
constexpr unsigned kExtra = 1;
#else
constexpr unsigned kExtra = 0;
#endif
unsigned outputs2[kExtra];

void readOutputs(Dut &dut) {
  // Explicit list: no reliance on member layout.
  pyc::cpp::Wire<8> *const o[] = {
      &dut.o0,  &dut.o1,  &dut.o2,  &dut.o3,  &dut.o4,  &dut.o5,  &dut.o6,  &dut.o7,
      &dut.o8,  &dut.o9,  &dut.o10, &dut.o11, &dut.o12, &dut.o13, &dut.o14, &dut.o15,
      &dut.o16, &dut.o17, &dut.o18, &dut.o19, &dut.o20, &dut.o21, &dut.o22, &dut.o23,
      &dut.o24, &dut.o25, &dut.o26, &dut.o27, &dut.o28, &dut.o29, &dut.o30, &dut.o31,
      &dut.o32, &dut.o33, &dut.o34, &dut.o35, &dut.o36, &dut.o37, &dut.o38, &dut.o39,
      &dut.o40, &dut.o41, &dut.o42, &dut.o43, &dut.o44, &dut.o45, &dut.o46, &dut.o47,
      &dut.o48, &dut.o49, &dut.o50, &dut.o51, &dut.o52, &dut.o53, &dut.o54, &dut.o55,
      &dut.o56, &dut.o57, &dut.o58, &dut.o59, &dut.o60, &dut.o61, &dut.o62, &dut.o63,
      &dut.o64, &dut.o65, &dut.o66, &dut.o67, &dut.o68, &dut.o69, &dut.o70, &dut.okonst,
      &dut.orelay, &dut.ogrand};
  static_assert(sizeof(o) / sizeof(o[0]) == kOutputs, "one entry per output port");
  for (unsigned n = 0; n < kOutputs; ++n)
    outputs[n] = o[n]->word(0);
#ifdef PYC_TWO_INSTANCES
  outputs2[0] = dut.okonst2.word(0);
#endif
}

struct Fail {
  unsigned count = 0;
  // Records one comparison; only a real mismatch counts.
  void operator()(const char *what, unsigned i, unsigned n, unsigned got, unsigned want) {
    if (got == want)
      return;
    if (count < 10)
      std::printf("%s cycle=%u port=%u got=%u want=%u\n", what, i, n, got, want);
    ++count;
  }
};

}  // namespace

int main() {
  Dut dut;
  constexpr unsigned kCycles = 96;
  unsigned long long checksum = 0;
  Fail fail;
  // The cache flags exist in both builds; only the cache-enabled build sets
  // and consumes them, so the tag checks are compiled out for the control run.
  // A parallel parent (the two-instance fixture emitted with
  // --cpp-parallel-instances) is not on the protocol either: its helper never
  // reads the tag, so tick_commit() does not set it.
#if !defined(PYC_DISABLE_INSTANCE_EVAL_CACHE) && !defined(PYC_PARALLEL_PARENT)
  auto tagCheck = [&](const char *what, unsigned i, const bool &flag, bool want) {
    fail(what, i, 0, flag ? 1u : 0u, want ? 1u : 0u);
  };
#define PYC_TAG(what, flag, want) tagCheck(what, i, flag, want)
#else
#define PYC_TAG(what, flag, want) ((void)0)
#endif

  pyc::cpp::Wire<1> *const pads[] = {&dut.p0,  &dut.p1,  &dut.p2,  &dut.p3,
                                     &dut.p4,  &dut.p5,  &dut.p6,  &dut.p7,
                                     &dut.p8,  &dut.p9,  &dut.p10, &dut.p11};

  auto check = [&](unsigned i, const char *when, unsigned r, unsigned d) {
    for (unsigned n = 0; n < 71; ++n)
      fail("Q", i, n, outputs[n], (r ^ n) & 0xffu);
    fail("KONST", i, 71, outputs[71], 7u);
    fail("RELAY", i, 72, outputs[72], (d ^ 1u) & 0xffu);
    fail("GRAND", i, 73, outputs[73], (r ^ 1u) & 0xffu);
#ifdef PYC_TWO_INSTANCES
    fail("KONST2", i, 74, outputs2[0], 7u);   // the sibling instance's constant
#endif
    (void)when;
  };

  auto accumulate = [&](unsigned mul) {
    for (unsigned n = 0; n < kOutputs; ++n)
      checksum += static_cast<unsigned long long>(outputs[n]) * (n + mul);
#ifdef PYC_TWO_INSTANCES
    checksum += static_cast<unsigned long long>(outputs2[0]) * (74u + mul);
#endif
  };

  unsigned r = 0;  // software model of the child's register
  unsigned d = 0;

  // Harness order, as Rocket's bench uses:
  //   clk=1, eval, tick_sample, tick_commit, eval   (rising edge)
  //   clk=0, tick_sample, tick_commit, eval         (falling edge)
  //
  // Stimulus: d changes on most cycles, but every 8th cycle holds the previous
  // value for 3 cycles, and the pads toggle slowly. The state-only path (a
  // clock edge with no input change) is taken after every edge; holding d
  // additionally makes the *first* eval() of a cycle a cache hit, so the only
  // work in that cycle is the state-only re-entry.
  for (unsigned i = 0; i < kCycles; ++i) {
    const bool rst = i < 3;
    const bool hold = (i / 8u) % 3u == 2u && (i % 8u) < 3u;
    if (!hold)
      d = static_cast<unsigned>((i * 37u + 11u) & 0xffu);
    dut.rst = pyc::cpp::Wire<1>(rst ? 1 : 0);
    dut.d = pyc::cpp::Wire<8>(d);
    for (unsigned k = 0; k < 12; ++k)
      *pads[k] = pyc::cpp::Wire<1>(((i >> k) & 1u) && (k % 3 == 0) ? 1 : 0);

    dut.clk = pyc::cpp::Wire<1>(1);
    dut.eval();
    readOutputs(dut);
    check(i, "pre-rise", r, d);
    dut.tick_sample();
    dut.tick_commit();
    // The forced invalidation is tagged as state-only (see tick_commit() in
    // the generated BTop); the helper consumes the tag on the next eval().
    PYC_TAG("TAG-RISE", dut.u_child__inst_eval_cache_state_dirty, true);
    PYC_TAG("TAG-RISE-GRAND", dut.u_child__inst->u_grand__inst_eval_cache_state_dirty, true);
    r = rst ? 0u : d;  // the rising edge sampled d (reset forces 0)
    dut.eval();
    PYC_TAG("CONSUMED-RISE", dut.u_child__inst_eval_cache_state_dirty, false);
    readOutputs(dut);
    check(i, "post-rise", r, d);
    accumulate(1u);

    dut.clk = pyc::cpp::Wire<1>(0);
    dut.tick_sample();
    dut.tick_commit();
    PYC_TAG("TAG-FALL", dut.u_child__inst_eval_cache_state_dirty, true);
    dut.eval();
    PYC_TAG("CONSUMED-FALL", dut.u_child__inst_eval_cache_state_dirty, false);
    readOutputs(dut);
    check(i, "post-fall", r, d);
    accumulate(3u);
  }

  std::printf("cycles=%u checksum=%016llx\n", kCycles, checksum);
  if (fail.count) {
    std::printf("SEMANTIC FAILURES: %u\n", fail.count);
    return 1;
  }
  return 0;
}
