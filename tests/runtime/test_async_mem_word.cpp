#include "pyc_async_mem.hpp"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <vector>

namespace {

using pyc::cpp::Wire;

std::uint64_t g_trace = 1469598103934665603ull;

void traceMix(std::uint64_t v) {
  g_trace ^= v;
  g_trace *= 1099511628211ull;
}

template <unsigned DataWidth>
constexpr std::uint64_t dataMask() {
  return (DataWidth >= 64) ? ~std::uint64_t{0} : ((std::uint64_t{1} << DataWidth) - 1);
}

template <unsigned DataWidth>
constexpr std::uint8_t fullStrb() {
  return static_cast<std::uint8_t>((1u << (DataWidth / 8)) - 1u);
}

template <unsigned DataWidth>
std::uint8_t refByte(const std::vector<std::uint8_t> &ref, std::size_t addr) {
  return (addr < ref.size()) ? ref[addr] : std::uint8_t{0};
}

// Legacy byte-wise read, kept as the bit-exact reference for the word path.
template <unsigned DataWidth>
std::uint64_t refRead(const std::vector<std::uint8_t> &ref, std::size_t base) {
  std::uint64_t v = 0;
  for (unsigned i = 0; i < DataWidth / 8; i++)
    v |= static_cast<std::uint64_t>(refByte<DataWidth>(ref, base + i)) << (8u * i);
  return v;
}

// Legacy byte-wise strb write.
template <unsigned DataWidth>
void refWrite(std::vector<std::uint8_t> &ref, std::size_t base, std::uint64_t data, std::uint8_t strb) {
  for (unsigned i = 0; i < DataWidth / 8; i++) {
    if (((strb >> i) & 1u) == 0)
      continue;
    std::size_t ai = base + i;
    if (ai >= ref.size())
      continue;
    ref[ai] = static_cast<std::uint8_t>((data >> (8u * i)) & 0xFFu);
  }
}

template <unsigned DataWidth, std::size_t Depth>
struct Fixture {
  static constexpr unsigned Strb = DataWidth / 8;
  using M = pyc::cpp::pycAsyncMemNM<16, DataWidth, Depth, 1, 1>;
  Wire<1> clk{0};
  Wire<1> ren{1};
  Wire<16> raddr{0};
  Wire<DataWidth> rdata{0};
  Wire<1> wvalid{0};
  Wire<16> waddr{0};
  Wire<DataWidth> wdata{0};
  Wire<Strb> wstrb{0};
  const Wire<1> *rens[1] = {&ren};
  const Wire<16> *raddrs[1] = {&raddr};
  Wire<DataWidth> *rdatas[1] = {&rdata};
  const Wire<1> *wvalids[1] = {&wvalid};
  const Wire<16> *waddrs[1] = {&waddr};
  const Wire<DataWidth> *wdatas[1] = {&wdata};
  const Wire<Strb> *wstrbs[1] = {&wstrb};
  M m{clk, rens, raddrs, rdatas, wvalids, waddrs, wdatas, wstrbs};
  std::vector<std::uint8_t> ref = std::vector<std::uint8_t>(Depth, 0u);

  void tick() {
    clk = Wire<1>(0);
    m.tick_sample();
    clk = Wire<1>(1);
    m.tick_sample();
  }

  std::uint64_t read(std::size_t base) {
    raddr = Wire<16>(static_cast<std::uint64_t>(base));
    m.eval();
    return rdata.value();
  }

  void write(std::size_t base, std::uint64_t data, std::uint8_t strb) {
    wvalid = Wire<1>(1);
    waddr = Wire<16>(static_cast<std::uint64_t>(base));
    wdata = Wire<DataWidth>(data);
    wstrb = Wire<Strb>(static_cast<std::uint64_t>(strb));
    tick();
    m.tick_commit();
    wvalid = Wire<1>(0);
  }

  void checkMem(const char *tag) {
    for (std::size_t a = 0; a < Depth; a++) {
      std::uint8_t got = m.peekByte(a);
      if (got != ref[a]) {
        std::printf("FAIL %s byte[%zu]=%02x want %02x\n", tag, a, static_cast<unsigned>(got),
                    static_cast<unsigned>(ref[a]));
        std::exit(1);
      }
      traceMix(got);
    }
  }

  void expectRead(const char *tag) {
    std::size_t base = static_cast<std::size_t>(raddr.value());
    std::uint64_t want = refRead<DataWidth>(ref, base);
    m.eval();
    std::uint64_t rv = rdata.value();
    if (rv != want) {
      std::printf("FAIL %s read[%zu]=%016llx want %016llx\n", tag, base,
                  static_cast<unsigned long long>(rv), static_cast<unsigned long long>(want));
      std::exit(1);
    }
    traceMix(rv);
  }
};

template <unsigned DataWidth>
void deterministic() {
  constexpr std::uint8_t kFull = fullStrb<DataWidth>();
  constexpr unsigned kb = DataWidth / 8;
  constexpr std::size_t kDepth = 37;
  using F = Fixture<DataWidth, kDepth>;
  F f;
  const std::uint64_t pats[] = {0x0102030405060708ull, 0xFFFFFFFFFFFFFFFFull, 0x8000000000000001ull,
                                0xDEADBEEFCAFEBABEull};
  constexpr std::uint64_t dm = dataMask<DataWidth>();
  // Aligned full-width write + read.
  std::size_t idx = 0;
  for (std::size_t base = 0; base + kb <= kDepth; base += kb) {
    std::uint64_t d = pats[idx % 4] & dm;
    f.write(base, d, kFull);
    refWrite<DataWidth>(f.ref, base, d, kFull);
    f.checkMem("aligned-write");
    f.expectRead("aligned-read");
    idx++;
  }
  // Misaligned in-bounds full-width write + read (word path, any alignment).
  for (std::size_t base = 3; base + 1 <= kDepth; base += kb) {
    std::uint64_t d = pats[(base / kb) % 4] & dm;
    f.write(base, d, kFull);
    refWrite<DataWidth>(f.ref, base, d, kFull);
    f.checkMem("misaligned-write");
    f.expectRead("misaligned-read");
  }
  // Partial strobes at aligned and misaligned addresses.
  const std::uint8_t strbs[] = {
      0x01, static_cast<std::uint8_t>(1u << (kb - 1)),
      static_cast<std::uint8_t>(((1u << (kb / 2)) - 1u) & 0xFFu),
      static_cast<std::uint8_t>((((1u << (kb / 2)) - 1u) << (kb - kb / 2)) & 0xFFu),
      static_cast<std::uint8_t>(0x55u & kFull), static_cast<std::uint8_t>(kFull ^ 0x01u)};
  for (unsigned i = 0; i < 6; i++) {
    std::size_t base = (i & 1u) ? (5u + kb * i) : (kb * i);
    std::uint64_t d = pats[i % 4] & dm;
    f.write(base, d, strbs[i]);
    refWrite<DataWidth>(f.ref, base, d, strbs[i]);
    f.checkMem("partial-write");
    f.expectRead("partial-read");
  }
  // Out-of-range: tail access whose high bytes fall outside DepthBytes.
  const std::size_t tail = kDepth - kb + 1;
  std::uint64_t td = 0x1122334455667788ull & dm;
  f.write(tail, td, kFull);
  refWrite<DataWidth>(f.ref, tail, td, kFull);
  f.checkMem("oor-tail-write");
  for (std::size_t base : {kDepth - kb, tail, kDepth, kDepth + 3}) {
    f.raddr = Wire<16>(static_cast<std::uint64_t>(base));
    f.expectRead("oor-read");
  }
  // Aligned write fully in range near the end, and one entirely past the end.
  const std::size_t lastAligned = kb * (kDepth / kb) - kb;
  f.write(lastAligned, 0xA5A5A5A5A5A5A5A5ull & dm, kFull);
  refWrite<DataWidth>(f.ref, lastAligned, 0xA5A5A5A5A5A5A5A5ull & dm, kFull);
  f.checkMem("tail-aligned-write");
  f.write(kDepth + 3, 0x5A5A5A5A5A5A5A5Aull & dm, kFull);
  refWrite<DataWidth>(f.ref, kDepth + 3, 0x5A5A5A5A5A5A5A5Aull & dm, kFull);
  f.checkMem("past-end-write");
}

template <unsigned DataWidth>
void sameCycle() {
  constexpr std::uint8_t kFull = fullStrb<DataWidth>();
  constexpr unsigned kb = DataWidth / 8;
  constexpr std::uint64_t dm = dataMask<DataWidth>();
  using F = Fixture<DataWidth, 64>;
  F f;
  // Populate two words, then read-during-write in the same cycle.
  f.write(0, 0x0011223344556677ull & dm, kFull);
  refWrite<DataWidth>(f.ref, 0, 0x0011223344556677ull & dm, kFull);
  f.write(kb, 0x8899AABBCCDDEEFFull & dm, kFull);
  refWrite<DataWidth>(f.ref, kb, 0x8899AABBCCDDEEFFull & dm, kFull);

  // Aligned full-width write with raddr pointing at the written word.
  f.wvalid = Wire<1>(1);
  f.waddr = Wire<16>(0);
  f.wdata = Wire<DataWidth>(dm);
  f.wstrb = Wire<DataWidth / 8>(kFull);
  f.raddr = Wire<16>(0);
  f.tick();
  refWrite<DataWidth>(f.ref, 0, dm, kFull);
  auto changed = f.m.tick_commit();
  if (f.rdata.value() != refRead<DataWidth>(f.ref, 0)) {
    std::printf("FAIL same-cycle aligned rdata %016llx\n",
                static_cast<unsigned long long>(f.rdata.value()));
    std::exit(1);
  }
  if ((changed & pyc::cpp::BaseElement::kChanged) == 0) {
    std::puts("FAIL same-cycle change bit");
    std::exit(1);
  }
  traceMix(f.rdata.value());

  // Misaligned partial write with raddr on the same byte range.
  const std::uint8_t pstrb = static_cast<std::uint8_t>((kFull >> 1u) & 0xFFu);
  f.wvalid = Wire<1>(1);
  f.waddr = Wire<16>(static_cast<std::uint64_t>(kb + 1));
  f.wdata = Wire<DataWidth>(0x0102030405060708ull & dm);
  f.wstrb = Wire<DataWidth / 8>(pstrb);
  f.raddr = Wire<16>(kb);
  f.tick();
  refWrite<DataWidth>(f.ref, kb + 1, 0x0102030405060708ull & dm, pstrb);
  f.m.tick_commit();
  if (f.rdata.value() != refRead<DataWidth>(f.ref, kb)) {
    std::printf("FAIL same-cycle partial rdata %016llx\n",
                static_cast<unsigned long long>(f.rdata.value()));
    std::exit(1);
  }
  traceMix(f.rdata.value());
  f.checkMem("same-cycle");
}

template <unsigned DataWidth>
void watchSemantics() {
  constexpr std::uint8_t kFull = fullStrb<DataWidth>();
  constexpr unsigned kb = DataWidth / 8;
  constexpr std::uint64_t dm = dataMask<DataWidth>();
  using F = Fixture<DataWidth, 64>;
  F f;
  const std::uint64_t d = 0x0123456789ABCDEFull & dm;
  f.m.mem_watch(0, 63);
  f.write(2 * kb, d, kFull);
  refWrite<DataWidth>(f.ref, 2 * kb, d, kFull);
  const auto &evs = f.m.mem_watch_events();
  std::uint64_t writeEv = 0;
  for (const auto &ev : evs)
    if (ev.kind == F::M::MemWatchEvent::Kind::Write)
      writeEv = ev.data.value();
  if (writeEv != d) {
    std::puts("FAIL watch write event");
    std::exit(1);
  }
  traceMix(writeEv);
  f.m.mem_watch_clear();
  f.raddr = Wire<16>(2 * kb);
  f.m.eval();
  const auto &revs = f.m.mem_watch_events();
  if (revs.size() != 1 || revs[0].kind != F::M::MemWatchEvent::Kind::Read ||
      revs[0].data.value() != d) {
    std::puts("FAIL watch read event");
    std::exit(1);
  }
  traceMix(revs[0].data.value());
}

template <unsigned DataWidth>
void fuzz() {
  constexpr std::uint8_t kFull = fullStrb<DataWidth>();
  constexpr unsigned kb = DataWidth / 8;
  constexpr std::uint64_t dm = dataMask<DataWidth>();
  constexpr std::size_t kDepth = 45;
  using F = Fixture<DataWidth, kDepth>;
  F f;
  std::uint64_t s = 0x123456789ABCDEFull;
  auto next = [&]() {
    s = s * 6364136223846793005ull + 1442695040888963407ull;
    return s;
  };
  for (unsigned it = 0; it < 4000; it++) {
    std::uint64_t r0 = next();
    std::size_t base = static_cast<std::size_t>(r0 % (kDepth + 2 * kb));
    std::uint64_t data = next() & dm;
    std::uint8_t strb = static_cast<std::uint8_t>(next() & kFull);
    std::size_t rd = static_cast<std::size_t>(next() % (kDepth + 2 * kb));
    const bool doWrite = ((next() >> 63) != 0) || (it % 3 == 0);

    f.wvalid = Wire<1>(doWrite ? 1u : 0u);
    f.waddr = Wire<16>(static_cast<std::uint64_t>(base));
    f.wdata = Wire<DataWidth>(data);
    f.wstrb = Wire<DataWidth / 8>(strb);
    f.raddr = Wire<16>(static_cast<std::uint64_t>(rd));
    f.tick();
    if (doWrite)
      refWrite<DataWidth>(f.ref, base, data, strb);
    f.m.tick_commit();
    if (f.rdata.value() != refRead<DataWidth>(f.ref, rd)) {
      std::printf("FAIL fuzz it=%u base=%zu rd=%zu strb=%02x\n", it, base, rd,
                  static_cast<unsigned>(strb));
      std::exit(1);
    }
    traceMix(f.rdata.value());
    if (it % 97 == 0)
      f.checkMem("fuzz");
  }
  f.checkMem("fuzz-final");
  std::uint64_t h = 1469598103934665603ull;
  for (std::size_t i = 0; i < kDepth; i++) {
    h ^= static_cast<std::uint64_t>(f.ref[i]);
    h *= 1099511628211ull;
  }
  if (f.m.mem_hash() != h) {
    std::puts("FAIL mem_hash");
    std::exit(1);
  }
}

// Depth smaller than a word must keep using the byte path.
template <unsigned DataWidth>
void narrowDepth() {
  constexpr std::uint8_t kFull = fullStrb<DataWidth>();
  constexpr std::uint64_t dm = dataMask<DataWidth>();
  using F = Fixture<DataWidth, 5>;
  F f;
  f.write(0, 0x0102030405060708ull & dm, kFull);
  refWrite<DataWidth>(f.ref, 0, 0x0102030405060708ull & dm, kFull);
  f.checkMem("narrow-write");
  f.expectRead("narrow-read");
  f.write(2, 0x1112131415161718ull & dm, kFull);
  refWrite<DataWidth>(f.ref, 2, 0x1112131415161718ull & dm, kFull);
  f.checkMem("narrow-tail");
  f.expectRead("narrow-tail-read");
}

template <unsigned DataWidth>
void runAll() {
  deterministic<DataWidth>();
  sameCycle<DataWidth>();
  watchSemantics<DataWidth>();
  fuzz<DataWidth>();
  narrowDepth<DataWidth>();
}

} // namespace

int main() {
  runAll<8>();
  runAll<16>();
  runAll<32>();
  runAll<64>();
  std::printf("ASYNC_MEM_WORD_TRACE %016llx\n", static_cast<unsigned long long>(g_trace));
  std::puts("ASYNC_MEM_WORD_TEST_OK");
  return 0;
}
