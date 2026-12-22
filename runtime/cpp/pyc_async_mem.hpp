#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iomanip>
#include <ostream>
#include <utility>
#include <vector>

#include "pyc_bits.hpp"
#include "pyc_component.hpp"

namespace pyc::cpp {

// Byte-addressed N-read x M-write memory with combinational reads.
//
// - `DepthBytes` is in bytes.
// - Read port k returns `ren[k] ? mem[raddr[k] ...] : 0`, assembled
//   little-endian from successive bytes.
// - Write ports apply in index order on the clock edge; a higher index wins a
//   same-address conflict. Writes use `wstrb` byte enables relative to `waddr`.
// - Reads observe the pre-write array (old-data RDW).
// - Addresses are low-bit indexed into host `size_t`; out-of-range bytes are 0.
template <unsigned AddrWidth, unsigned DataWidth, std::size_t DepthBytes,
          unsigned RPorts, unsigned WPorts>
class pycAsyncMemNM
    : public ClockedElement<
          pycAsyncMemNM<AddrWidth, DataWidth, DepthBytes, RPorts, WPorts>> {
public:
  using change_mask_t = BaseElement::change_mask_t;

  static_assert(DataWidth > 0, "pycAsyncMemNM requires DataWidth > 0");
  static_assert((DataWidth % 8) == 0,
                "pycAsyncMemNM requires DataWidth divisible by 8");
  static_assert(DepthBytes > 0, "pycAsyncMemNM requires DepthBytes > 0");
  static_assert(RPorts > 0 && RPorts <= 64, "pycAsyncMemNM RPorts in 1..64");
  static_assert(WPorts > 0, "pycAsyncMemNM WPorts must be > 0");
  static constexpr unsigned StrbWidth = DataWidth / 8;

  pycAsyncMemNM(Wire<1> &clk,
                const Wire<1> *const *rens,
                const Wire<AddrWidth> *const *raddrs,
                Wire<DataWidth> *const *rdatas,
                const Wire<1> *const *wvalids,
                const Wire<AddrWidth> *const *waddrs,
                const Wire<DataWidth> *const *wdatas,
                const Wire<StrbWidth> *const *wstrbs,
                const std::uint8_t *initBytes = nullptr)
      : ClockedElement<pycAsyncMemNM<AddrWidth, DataWidth, DepthBytes, RPorts,
                                     WPorts>>(clk),
        mem_(DepthBytes, 0u) {
    for (unsigned i = 0; i < RPorts; ++i) {
      ren[i] = rens[i];
      raddr[i] = raddrs[i];
      rdata[i] = rdatas[i];
    }
    for (unsigned k = 0; k < WPorts; ++k) {
      wvalid[k] = wvalids[k];
      waddr[k] = waddrs[k];
      wdata[k] = wdatas[k];
      wstrb[k] = wstrbs[k];
    }
    if (initBytes)
      std::copy(initBytes, initBytes + DepthBytes, mem_.begin());
    eval();
  }

  struct MemWatchEvent {
    enum class Kind : std::uint8_t { Read = 0, Write = 1 };
    Kind kind = Kind::Read;
    std::uint8_t port = 0;
    std::size_t addr = 0; // byte address
    Wire<DataWidth> data{};
    Wire<StrbWidth> strb{};
  };

  // Decision 0006: memory observability supports hash/watch/dump.
  //
  // Notes:
  // - For byte memories, `addr`/watch ranges are in bytes.
  // - Read events are recorded when `eval()` recomputes a read port.
  // - Write events are recorded on the active clock edge per asserted port.
  void mem_watch(std::size_t lo, std::size_t hi) {
    if (lo > hi)
      std::swap(lo, hi);
    watch_enabled_ = true;
    watch_lo_ = lo;
    watch_hi_ = hi;
    watch_events_.clear();
  }
  void mem_watch_disable() {
    watch_enabled_ = false;
    watch_events_.clear();
  }
  bool mem_watch_enabled() const { return watch_enabled_; }
  void mem_watch_clear() { watch_events_.clear(); }
  const std::vector<MemWatchEvent> &mem_watch_events() const {
    return watch_events_;
  }

  std::uint64_t mem_hash(
      std::size_t lo = 0,
      std::size_t hi = (DepthBytes > 0 ? DepthBytes - 1 : 0)) const {
    if (lo > hi)
      std::swap(lo, hi);
    if (hi >= DepthBytes)
      hi = DepthBytes - 1;

    std::uint64_t h = 1469598103934665603ull;
    for (std::size_t i = lo; i <= hi; ++i) {
      h ^= static_cast<std::uint64_t>(mem_[i]);
      h *= 1099511628211ull;
    }
    return h;
  }

  void mem_dump(
      std::ostream &os, std::size_t lo = 0,
      std::size_t hi = (DepthBytes > 0 ? DepthBytes - 1 : 0)) const {
    if (lo > hi)
      std::swap(lo, hi);
    if (hi >= DepthBytes)
      hi = DepthBytes - 1;

    for (std::size_t i = lo; i <= hi; ++i) {
      os << "{\"addr\":" << i << ",\"byte\":\"0x" << std::hex
         << std::setw(2) << std::setfill('0')
         << static_cast<unsigned>(mem_[i]) << std::dec << "\"}\n";
    }
  }

  void eval() {
    bool unchanged = evalValid && !dataDirty;
    if (unchanged) {
      for (unsigned i = 0; i < RPorts; ++i) {
        if (ren[i]->toBool() != lastEvalRen[i] ||
            toIndex(*raddr[i]) != lastEvalRaddr[i]) {
          unchanged = false;
          break;
        }
      }
    }
    if (unchanged)
      return;

    for (unsigned i = 0; i < RPorts; ++i) {
      const bool enabled = ren[i]->toBool();
      const std::size_t base = toIndex(*raddr[i]);
      Wire<DataWidth> v = Wire<DataWidth>(0);
      if (enabled) {
        bool wordRead = false;
        if constexpr (kAlignedWordFastPath && DepthBytes >= kWordBytes) {
          if (base <= DepthBytes - kWordBytes) {
            v = Wire<DataWidth>(loadWord(mem_.data() + base));
            wordRead = true;
          }
        }
        if (!wordRead) {
          for (unsigned j = 0; j < StrbWidth; ++j) {
            std::size_t ai = base + static_cast<std::size_t>(j);
            std::uint8_t b = (ai < DepthBytes) ? mem_[ai] : 0u;
            Wire<DataWidth> byteW = zext<DataWidth, 8>(Wire<8>(b));
            v = v | shl<DataWidth>(byteW, 8u * j);
          }
        }
      }
      *rdata[i] = v;
      lastEvalRen[i] = enabled;
      lastEvalRaddr[i] = base;

      if (watch_enabled_ && enabled) {
        const std::size_t lo = base;
        const std::size_t hi =
            base + static_cast<std::size_t>(StrbWidth ? (StrbWidth - 1) : 0);
        if (!(hi < watch_lo_ || lo > watch_hi_)) {
          MemWatchEvent ev;
          ev.kind = MemWatchEvent::Kind::Read;
          ev.port = static_cast<std::uint8_t>(i);
          ev.addr = base;
          ev.data = v;
          ev.strb = Wire<StrbWidth>(0);
          watch_events_.push_back(ev);
        }
      }
    }
    evalValid = true;
    dataDirty = false;
  }

  void tick_sample() {
    const bool posedge = this->rise(this->clk.toBool());
    for (unsigned k = 0; k < WPorts; ++k) {
      pendingWrite[k] = false;
      if (posedge && wvalid[k]->toBool()) {
        pendingWrite[k] = true;
        latchedWaddr[k] = toIndex(*waddr[k]);
        latchedWdata[k] = *wdata[k];
        latchedWstrb[k] = *wstrb[k];
      }
    }
  }

  // True between the edge that staged a write and the commit applying it.
  bool has_pending() const {
    for (unsigned k = 0; k < WPorts; ++k)
      if (pendingWrite[k])
        return true;
    return false;
  }

  // Bit i reports a visible rdata change on read port i.
  change_mask_t tick_commit() {
    std::array<Wire<DataWidth>, RPorts> old{};
    for (unsigned i = 0; i < RPorts; ++i)
      old[i] = *rdata[i];

    for (unsigned k = 0; k < WPorts; ++k) {
      if (!pendingWrite[k])
        continue;
      const std::size_t base = latchedWaddr[k];
      bool wordWritten = false;
      if constexpr (kAlignedWordFastPath && DepthBytes >= kWordBytes) {
        if (base <= DepthBytes - kWordBytes &&
            latchedWstrb[k].value() == fullStrbMask()) {
          storeWord(mem_.data() + base, latchedWdata[k].value());
          wordWritten = true;
        }
      }
      if (!wordWritten) {
        for (unsigned j = 0; j < StrbWidth; ++j) {
          if (!latchedWstrb[k].bit(j))
            continue;
          std::size_t ai = base + static_cast<std::size_t>(j);
          if (ai >= DepthBytes)
            continue;
          Wire<8> byte = extract<8, DataWidth>(latchedWdata[k], 8u * j);
          mem_[ai] = static_cast<std::uint8_t>(byte.value() & 0xFFu);
        }
      }
      dataDirty = true;

      if (watch_enabled_) {
        const std::size_t lo = base;
        const std::size_t hi =
            base + static_cast<std::size_t>(StrbWidth ? (StrbWidth - 1) : 0);
        if (!(hi < watch_lo_ || lo > watch_hi_)) {
          MemWatchEvent ev;
          ev.kind = MemWatchEvent::Kind::Write;
          ev.port = static_cast<std::uint8_t>(k);
          ev.addr = base;
          ev.data = readWord(base);
          ev.strb = latchedWstrb[k];
          watch_events_.push_back(ev);
        }
      }
      pendingWrite[k] = false;
    }

    eval();
    change_mask_t changed = 0;
    for (unsigned i = 0; i < RPorts; ++i)
      if (*rdata[i] != old[i])
        changed |= BaseElement::change_bit(i);
    return changed;
  }

  // Convenience for testbenches.
  void pokeByte(std::size_t addr, std::uint8_t value) {
    if (addr < DepthBytes) {
      mem_[addr] = value;
      dataDirty = true;
    }
  }
  std::uint8_t peekByte(std::size_t addr) const {
    return (addr < DepthBytes) ? mem_[addr] : 0u;
  }

  std::uint32_t peek32(std::size_t addr) const {
    std::uint32_t v = 0;
    for (unsigned i = 0; i < 4; ++i) {
      std::size_t ai = addr + i;
      std::uint8_t b = (ai < DepthBytes) ? mem_[ai] : 0u;
      v |= (static_cast<std::uint32_t>(b) << (8u * i));
    }
    return v;
  }

public:
  const Wire<1> *ren[RPorts];
  const Wire<AddrWidth> *raddr[RPorts];
  Wire<DataWidth> *rdata[RPorts];

  const Wire<1> *wvalid[WPorts];
  const Wire<AddrWidth> *waddr[WPorts];
  const Wire<DataWidth> *wdata[WPorts];
  const Wire<StrbWidth> *wstrb[WPorts];

  bool pendingWrite[WPorts] = {};
  std::size_t latchedWaddr[WPorts] = {};
  Wire<DataWidth> latchedWdata[WPorts] = {};
  Wire<StrbWidth> latchedWstrb[WPorts] = {};
  bool evalValid = false;
  bool dataDirty = true;
  bool lastEvalRen[RPorts] = {};
  std::size_t lastEvalRaddr[RPorts] = {};

  std::vector<std::uint8_t> mem_;

private:
  static constexpr std::size_t kWordBytes = StrbWidth;

  static constexpr std::uint64_t fullStrbMask() {
    return (std::uint64_t{1} << StrbWidth) - 1;
  }

  // In-bounds full-width accesses take one host memcpy; needs little-endian
  // byte order and a width that fits one word. memcpy handles unaligned
  // addresses; only accesses crossing the array end keep the byte path.
  static constexpr bool kAlignedWordFastPath =
      (DataWidth <= 64) &&
#if defined(__BYTE_ORDER__) && defined(__ORDER_LITTLE_ENDIAN__) && (__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__)
      true;
#else
      false;
#endif

  static std::uint64_t loadWord(const std::uint8_t *p) {
    std::uint64_t w = 0;
    std::memcpy(&w, p, kWordBytes);
    return w;
  }

  static void storeWord(std::uint8_t *p, std::uint64_t w) { std::memcpy(p, &w, kWordBytes); }

  static constexpr std::size_t toIndex(Wire<AddrWidth> addr) {
    if constexpr (AddrWidth <= (sizeof(std::size_t) * 8u))
      return static_cast<std::size_t>(addr.value());
    constexpr unsigned hostBits =
        static_cast<unsigned>(sizeof(std::size_t) * 8u);
    constexpr unsigned useBits = (AddrWidth < hostBits) ? AddrWidth : hostBits;
    std::size_t out = 0;
    for (unsigned i = 0; i < useBits; i++) {
      if (addr.bit(i))
        out |= (std::size_t{1} << i);
    }
    return out;
  }

  Wire<DataWidth> readWord(std::size_t base) const {
    Wire<DataWidth> v = Wire<DataWidth>(0);
    for (unsigned j = 0; j < StrbWidth; ++j) {
      std::size_t ai = base + static_cast<std::size_t>(j);
      std::uint8_t b = (ai < DepthBytes) ? mem_[ai] : 0u;
      v = v | shl<DataWidth>(zext<DataWidth, 8>(Wire<8>(b)), 8u * j);
    }
    return v;
  }

  bool watch_enabled_ = false;
  std::size_t watch_lo_ = 0;
  std::size_t watch_hi_ = 0;
  std::vector<MemWatchEvent> watch_events_{};
};

} // namespace pyc::cpp
