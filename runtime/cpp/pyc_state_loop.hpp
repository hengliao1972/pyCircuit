#pragma once

#include <cassert>
#include <cstdint>
#include <initializer_list>
#include <vector>

#include "pyc_bits.hpp"
#include "pyc_change_scheduler.hpp"

namespace pyc::cpp {

// State loops: all same-clock registers (RegLoop) or delay lines (DelayLoop)
// of one clock domain are updated by one generated loop instead of one call
// per object. Values are NOT merged in the IR: `q` stays the caller-owned
// Wire<W> (the model struct member), so comb reads, probe registry, trace and
// VCD paths need no adaptation.
//
// Semantics contract (matches the per-object pycReg / pycDelayLine):
//   compute(clkNow)   == tick_sample(clkNow) for every lane: one entry that
//     detects the edge from the level stored on the previous tick (rising
//     samples, falling drops the uncommitted sample, unchanged keeps the
//     no-sample path), so callers pass the level instead of picking a verb.
//   commit()          == tick_commit() for every lane; returns per-lane dirty
//     bitmaps (one bit per lane, 64 lanes per word) so the change-driven
//     fanout wake stays exactly as precise as the per-object path.

constexpr std::size_t loop_word_count(std::size_t lanes) {
  return (lanes + 63) / 64;
}

// Narrow lanes: a Wire<W> with W <= 8 stores its single word in one byte
// (Bits::storage_type == uint8_t). A lane keeps its q/d/init pointers in the
// uint64_t* slots of the lane tables, but when `narrow` is set they address one
// byte each and must only be accessed through lane_ld/lane_st (never as
// uint64_t). Narrow lanes are always one word wide; the staging arenas
// (qStore_, stages_, sampled_, qNext_) stay uint64_t, zero-extended.
namespace detail {
inline std::uint64_t lane_ld(const std::uint64_t *p, bool narrow) {
  return narrow ? std::uint64_t{*reinterpret_cast<const std::uint8_t *>(p)} : *p;
}
// Stores v into the lane unit at q; returns whether the stored value changed.
inline bool lane_st(std::uint64_t *q, std::uint64_t v, bool narrow) {
  if (narrow) {
    auto *b = reinterpret_cast<std::uint8_t *>(q);
    const auto nv = static_cast<std::uint8_t>(v);
    const bool changed = *b != nv;
    *b = nv;
    return changed;
  }
  const bool changed = *q != v;
  *q = v;
  return changed;
}
}  // namespace detail

// Root of the state-loop family (RegLoop / DelayLoop). The only state shared
// by every loop is the previous clock level: edge detection takes the clock
// level from the caller (group counterpart of ClockedElement::rise). Sampling
// and commit stay per-loop -- the two loops intentionally differ in pending
// bookkeeping and commit signatures, so this base is deliberately tiny.
class BaseLoop {
public:
  // The caller invokes the entries at a rising edge of the loop's clock.
  static bool rise(bool) { return true; }
};

// RegLoop: lanes of different widths share one loop, so the
// emitter groups by (loop id, fused) instead of (loop id, width, fused).
// Lane values are raw words (Wire<W>::data()). Phased lanes park their
// sampled next value in a packed arena (per-lane segment of kWords); fused
// lanes write q directly and never touch the arena. Write-intent probes
// read the lane storage itself (lane_write_data) after commit, so no second
// copy of the state is kept for observation. Semantics mirror the
// per-object pycReg exactly; the per-lane compare/copy loops are bounded
// by the runtime word count.
class RegLoop : public BaseLoop {
  // State the per-edge walks read, ahead of the lane tables. A loop of one
  // lane (nearly every loop) resolves that lane through the inline pointers.
  std::uint64_t *q0_ = nullptr;           // lane 0 q
  const std::uint64_t *d0_ = nullptr;     // lane 0 next
  const std::uint64_t *init0_ = nullptr;  // lane 0 reset value
  Wire<1> *rst_ = nullptr;  // one per loop: lanes are grouped by (clk, rst, en)
  Wire<1> *en_ = nullptr;
  std::uint64_t *marks0_ = nullptr;  // lane mark word; nullptr: no comb fanout
  const std::pair<unsigned, std::uint64_t> *wake0_ = nullptr;  // lane 0 fanout
  const std::pair<unsigned, std::uint64_t> *wake0End_ = nullptr;
  std::uint64_t *fusedPending_ = nullptr;
  std::uint64_t fusedPendingMask_ = 0;
  unsigned words0_ = 0;      // lane 0 word count
  bool narrow0_ = false;     // lane 0 is a one-byte lane
  bool single_ = false;      // exactly one lane
  bool always0_ = false;     // lane 0 next value has no comb producer
  bool fusedStale_ = true;
  bool go_ = false;          // the last rising edge enabled the loop
  bool probeBound_ = false;  // a consumer bound a lane via lane_pending()

public:
  struct Lane {
    std::uint64_t *q;
    std::uint64_t *d;
    Wire<1> *rst;
    Wire<1> *en;
    const std::uint64_t *init;
    unsigned words;  // ceil(width / 64), from the emitting reg
    bool narrow;     // one-byte storage (width <= 8): pointers address bytes

    Lane() : q(nullptr), d(nullptr), rst(nullptr), en(nullptr), init(nullptr), words(0), narrow(false) {}
    Lane(std::uint64_t *q_, std::uint64_t *d_, Wire<1> *rst_, Wire<1> *en_,
         const std::uint64_t *init_, unsigned words_)
        : q(q_), d(d_), rst(rst_), en(en_), init(init_), words(words_),
          narrow(false) {}
    Lane(std::uint8_t *q_, std::uint8_t *d_, Wire<1> *rst_, Wire<1> *en_,
         const std::uint8_t *init_, unsigned words_)
        : q(reinterpret_cast<std::uint64_t *>(q_)),
          d(reinterpret_cast<std::uint64_t *>(d_)), rst(rst_), en(en_),
          init(reinterpret_cast<const std::uint64_t *>(init_)), words(words_),
          narrow(true) {
      assert(words_ == 1 && "narrow lanes are one word wide");
    }
  };

  // Lane data pointers are stored structure-of-arrays: the hot sampling
  // loops stream q/d/init/words as contiguous arrays instead of chasing the
  // interleaved lane struct. rst/en are a single value per loop: the emitter
  // groups lanes by (clk, rst, en), so every lane of one loop shares the
  // same control wires by construction.
  void add_lanes(std::initializer_list<Lane> lanes) {
    for (const Lane &lane : lanes) {
      if (q_.empty()) {
        rst_ = lane.rst;
        en_ = lane.en;
      } else {
        assert(rst_ == lane.rst && en_ == lane.en &&
               "RegLoop lanes share one rst/en (emitter grouping invariant)");
      }
      q_.push_back(lane.q);
      d_.push_back(lane.d);
      init_.push_back(lane.init);
      words_.push_back(lane.words);
      narrow_.push_back(lane.narrow);
      laneOff_.push_back(qStore_.size());
      qStore_.resize(qStore_.size() + lane.words, 0);
      pending_.push_back(0);
    }
    dirty_.assign(loop_word_count(q_.size()), 0);
    pendingSeen_.assign(q_.size(), 0);
    single_ = q_.size() == 1;
    if (single_) {
      q0_ = q_[0];
      d0_ = d_[0];
      init0_ = init_[0];
      words0_ = words_[0];
      narrow0_ = narrow_[0] != 0;
    }
    n_ = q_.size();
    pendingBase_ = pendingLanes_.data();
    pendingCount_ = pendingLanes_.size();
    oneWord_ = n_ >= 1 && n_ <= 64;
    for (std::size_t i = 0; oneWord_ && i < n_; ++i)
      oneWord_ = words_[i] == 1;
  }

  std::size_t size() const { return q_.size(); }

  // Called on every tick, so the stored level never goes stale even when a
  // falling tick has no uncommitted sample to drop.
  void compute(bool clkNow) {
    if (__builtin_expect(!rise(clkNow), 1)) {
      drop_pending();
      return;
    }
    compute_rise(rst_->toBool());
  }

  // Reset-hoisted entry points: the emitter checks each reset signal once per
  // edge and calls compute_reset for asserted groups, compute_fast otherwise.
  void compute_fast(bool clkNow) {
    if (__builtin_expect(!rise(clkNow), 1)) {
      drop_pending();
      return;
    }
    compute_rise(false);
  }

  void compute_reset(bool clkNow) {
    if (__builtin_expect(!rise(clkNow), 1)) {
      drop_pending();
      return;
    }
    compute_rise(true);
  }

  void compute_rise(bool r) {
    pendingValid_ = true;
    const std::size_t n = q_.size();
    const bool go = r || en_->toBool();
    go_ = go;
    // A disabled edge samples nothing: qNext keeps its value and commit()
    // skips the walk. Only a lane a consumer bound carries a write-intent
    // flag; nobody reads the flag of an unbound lane.
    if (!pendingLanes_.empty())
      for (const std::size_t k : pendingLanes_)
        pending_[k] = static_cast<char>(go);
    if (!go)
      return;
    // Base pointers hoisted out of the walk (same shape as commit()).
    const std::uint64_t *const *const srcs = r ? init_.data() : d_.data();
    const unsigned *const words = words_.data();
    const char *const narrow = narrow_.data();
    const std::size_t *const laneOff = laneOff_.data();
    std::uint64_t *const store = qStore_.data();
    for (std::size_t i = 0; i < n; ++i) {
      const std::uint64_t *src = srcs[i];
      std::uint64_t *next = store + laneOff[i];
      if (words[i] == 1) {
        next[0] = detail::lane_ld(src, narrow[i] != 0);
      } else {
        for (unsigned w = 0; w < words[i]; ++w)
          next[w] = src[w];
      }
    }
  }

  // Applies pending updates, writes back through the lane's q pointer, and
  // returns the per-lane dirty bitmap (bit i set == lane i's q changed).
  // The returned bitmap is consumed (and cleared) by the wake walk
  // (FusedLaneWake/FlatLaneWake::apply), so no upfront memset: the only
  // reader in generated code clears as it walks, and add_lanes
  // zero-initializes once.
  std::vector<std::uint64_t> &commit() {
    // One commit per edge: the runner calls commit() again on the falling
    // edge, where there is nothing left to apply. pending_ is deliberately
    // not cleared per lane: writes are observed after commit (see
    // lane_pending), so the flag has to outlive the apply.
    if (__builtin_expect(!pendingValid_, 0))
      return dirty_;
    pendingValid_ = false;
    const std::size_t n = q_.size();
    // One rst/en per loop: lane 0's flag stands for every lane, so an edge
    // that found the loop disabled sampled nothing and skips the walk.
    if (n == 0 || !go_)
      return dirty_;
    for (std::size_t i = 0; i < n; ++i) {
      std::uint64_t *q = q_[i];
      const std::uint64_t *next = qStore_.data() + laneOff_[i];
      bool changed = false;
      if (narrow_[i]) {
        changed = detail::lane_st(q, next[0], true);
      } else {
        for (unsigned w = 0; w < words_[i]; ++w) {
          changed |= q[w] != next[w];
          q[w] = next[w];
        }
      }
      if (changed)
        mark_bit(dirty_.data(), i);
    }
    return dirty_;
  }

  // Tick-fuse single-phase update: consumed (and cleared) by the wake walk
  // (FusedLaneWake/FlatLaneWake::apply) — see commit().
  std::vector<std::uint64_t> &direct_commit() {
    return rst_->toBool() ? direct_commit_impl<true>()
                          : direct_commit_impl<false>();
  }

  std::vector<std::uint64_t> &direct_commit_fast() {
    return direct_commit_impl<false>();
  }

  std::vector<std::uint64_t> &direct_commit_reset() {
    return direct_commit_impl<true>();
  }

  template <bool Reset>
  std::vector<std::uint64_t> &direct_commit_impl() {
    // One control read per loop; a disabled edge skips the whole lane walk
    // (qNext keeps its last value, exactly as a per-lane `continue` would).
    if (__builtin_expect(Reset || en_->toBool(), 1)) {
      if (__builtin_expect(oneWord_, 1))
        commit_one_word(Reset ? init_.data() : d_.data());
      else
        commit_general(Reset);
      // Only lanes a consumer bound via lane_pending() carry write-intent
      // bookkeeping: an untouched probe costs nothing. No qNext mirror: the
      // write data a probe reads is q itself, after this edge.
      mark_pending(1);
    } else {
      mark_pending(0);
    }
    return dirty_;
  }

  // Publish only the lanes whose bit is set in
  // `marks` (word w carries lanes 64w..64w+63). Item-for-item the same update as
  // direct_commit() — one control read, the same init/d selection and q write,
  // the same dirty bits, the same pending restart for the lanes a consumer bound
  // via lane_pending() — with the lane set narrowed to the marks. There is no
  // shadow copy to refresh: write-intent probes read the lane's own q
  // (lane_write_data), which this walk writes directly.
  std::vector<std::uint64_t> &direct_commit_marked(const std::uint64_t *marks,
                                                   std::size_t words) {
    const bool r = rst_->toBool();
    if (__builtin_expect(r | en_->toBool(), 1)) {
      if (__builtin_expect(oneWord_, 1)) {
        if (words != 0 && marks[0] != 0)
          commit_one_word_marked(marks[0], r ? init_.data() : d_.data());
      } else {
        commit_marked_general(marks, words, r);
      }
      mark_pending(1);
    } else {
      mark_pending(0);
    }
    return dirty_;
  }

  // Writes lane i back from srcs[i]; returns whether q changed.
  static bool commit_lane(const std::uint64_t *const *srcs,
                          std::uint64_t *const *qp, const unsigned *laneWords,
                          const char *laneNarrow, std::size_t i) {
    const std::uint64_t *const src = srcs[i];
    std::uint64_t *const q = qp[i];
    if (laneWords[i] == 1) {
      const bool narrow = laneNarrow[i] != 0;
      return detail::lane_st(q, detail::lane_ld(src, narrow), narrow);
    }
    bool changed = false;
    for (unsigned k = 0; k < laneWords[i]; ++k) {
      changed |= q[k] != src[k];
      q[k] = src[k];
    }
    return changed;
  }

  // Fused single-phase commit driven from a generated table: tick_sample walks
  // one array of loops instead of emitting one gate/mark/commit block per loop.
  struct FusedWake {
    const unsigned *offsets = nullptr;  // lane prefix bounds, entries[lane] range
    const std::pair<unsigned, std::uint64_t> *entries = nullptr;
    unsigned words = 0;      // mark words
    std::uint64_t valid = 0; // lane bits in the last mark word

    // First fanout entry of one lane and the range of the entries behind
    // it, which few lanes have.
    struct Head {
      unsigned word;
      std::uint64_t mask;
      const std::pair<unsigned, std::uint64_t> *rest, *end;
    };

    // Marks the fanout words of one lane whose q changed.
    template <typename Comb>
    __attribute__((always_inline)) inline void wake(const Head &head,
                                                    Comb &comb) const {
      comb.markWordUnchecked(head.word, head.mask);
      for (const auto *k = head.rest, *e = head.end; k != e; ++k)
        comb.markWordUnchecked(k->first, k->second);
    }
  };

  // Marks and always-list are generated members; the wake tables are constexpr
  // rodata the generated registration points at once per loop. `pending` is
  // the walk word holding this loop's visit bit.
  void set_fused_commit(std::uint64_t *marks,
                        const std::pair<unsigned, std::uint64_t> *always,
                        unsigned alwaysCount, const unsigned *wakeOffsets,
                        const std::pair<unsigned, std::uint64_t> *wakeEntries,
                        unsigned words, std::uint64_t valid,
                        std::uint64_t *pending, std::uint64_t pendingMask) {
    fusedMarks_ = marks;
    fusedAlways_ = always;
    fusedAlwaysCount_ = alwaysCount;
    fusedWake_.offsets = wakeOffsets;
    fusedWake_.entries = wakeEntries;
    fusedWake_.words = words;
    fusedWake_.valid = valid;
    fusedPending_ = pending;
    fusedPendingMask_ = pendingMask;
    if (single_ && wakeEntries != nullptr) {
      marks0_ = marks;
      wake0_ = wakeEntries + wakeOffsets[0];
      wake0End_ = wakeEntries + wakeOffsets[1];
      always0_ = alwaysCount != 0;
    }
    if (!single_ && wakeEntries != nullptr) {
      wakeHeads_.resize(q_.size());
      for (std::size_t i = 0; i < q_.size(); ++i) {
        FusedWake::Head head{0u, 0, nullptr, nullptr};
        const unsigned begin = wakeOffsets[i];
        if (begin != wakeOffsets[i + 1])
          head = {wakeEntries[begin].first, wakeEntries[begin].second,
                  wakeEntries + begin + 1, wakeEntries + wakeOffsets[i + 1]};
        wakeHeads_[i] = head;
      }
    }
  }

  // One body for every fused loop in the generated tick table. A loop without
  // comb fanout has no marks to honor and commits all lanes directly.
  template <typename Comb>
  __attribute__((always_inline)) inline void fused_commit(Comb &comb) {
    if (rst_->toBool()) {
      if (__builtin_expect(single_, 1))
        fused_commit_one<true>(comb);
      else
        fused_commit_many<true>(comb);
    } else {
      if (__builtin_expect(single_, 1))
        fused_commit_one<false>(comb);
      else
        fused_commit_many<false>(comb);
    }
  }

  template <typename Comb>
  __attribute__((always_inline)) inline void fused_commit_fast(Comb &comb) {
    if (__builtin_expect(single_, 1))
      fused_commit_one<false>(comb);
    else
      fused_commit_many<false>(comb);
  }

  template <typename Comb>
  __attribute__((always_inline)) inline void fused_commit_reset(Comb &comb) {
    if (__builtin_expect(single_, 1))
      fused_commit_one<true>(comb);
    else
      fused_commit_many<true>(comb);
  }

  // The multi-lane walk, kept out of the inlined body above.
  template <bool Reset, typename Comb>
  __attribute__((noinline)) void fused_commit_many(Comb &comb) {
    if (fusedWake_.entries == nullptr) {
      direct_commit_impl<Reset>();
      return;
    }
    constexpr bool r = Reset;
    const bool go = r || en_->toBool();
    if (go) {
      // A stale loop or a reset selects every lane; otherwise the
      // always-marked lanes join the marks set since the last visit.
      if (fusedStale_ || r) {
        for (unsigned w = 0; w + 1 < fusedWake_.words; ++w)
          fusedMarks_[w] = ~std::uint64_t{0};
        fusedMarks_[fusedWake_.words - 1] = fusedWake_.valid;
      } else {
        for (unsigned i = 0; i < fusedAlwaysCount_; ++i)
          fusedMarks_[fusedAlways_[i].first] |= fusedAlways_[i].second;
      }
      // One pass over the mark words: every marked lane is written back from
      // its next value and wakes its fanout at once, in place of the dirty
      // bitmap round trip. The marks carry real lane bits only (the emitter
      // fills the last mark word with the lane tail mask), so no set bit can
      // index past q_.size().
      const std::uint64_t *const *const srcs = r ? init_.data() : d_.data();
      std::uint64_t *const *const qp = q_.data();
      const unsigned *const laneWords = words_.data();
      const char *const laneNarrow = narrow_.data();
      unsigned base = 0;
      for (unsigned w = 0; w < fusedWake_.words; ++w, base += 64) {
        std::uint64_t bits = fusedMarks_[w];
        fusedMarks_[w] = 0;
        while (bits != 0) {
          const unsigned bit = static_cast<unsigned>(__builtin_ctzll(bits));
          bits &= bits - 1;
          const std::size_t i = base + bit;
          if (commit_lane(srcs, qp, laneWords, laneNarrow, i))
            fusedWake_.wake(wakeHeads_[i], comb);
        }
      }
      mark_pending(1);
    } else {
      for (unsigned w = 0; w < fusedWake_.words; ++w)
        fusedMarks_[w] = 0;
      mark_pending(0);
    }
    fusedStale_ = !go || r;
    // Lanes a consumer bound via lane_pending() need the write-intent flags
    // at every edge: re-arm the visit bit so the next edge visits again.
    if (!pendingLanes_.empty())
      *fusedPending_ |= fusedPendingMask_;
  }

  // One-lane shape of fused_commit(): the same update as the walk above with
  // the lane set fixed to lane 0, so a visit touches neither the lane tables
  // nor the dirty bitmap.
  template <bool Reset, typename Comb>
  __attribute__((always_inline)) inline void fused_commit_one(Comb &comb) {
    constexpr bool r = Reset;
    const bool go = r || en_->toBool();
    const bool fanout = marks0_ != nullptr;
    const std::uint64_t marked = fanout ? *marks0_ : 0;
    if (go) {
      // No comb fanout commits on every enabled edge; otherwise the lane is
      // selected by a stale loop (its last visit found it disabled), by an
      // always-marked next value or by a lane mark set since the last visit.
      if (!fanout || fusedStale_ || r || always0_ || (marked & 1)) {
        const std::uint64_t *const src = r ? init0_ : d0_;
        std::uint64_t *const q = q0_;
        bool changed;
        if (__builtin_expect(words0_ == 1, 1)) {
          changed = detail::lane_st(q, detail::lane_ld(src, narrow0_), narrow0_);
        } else {
          changed = false;
          for (unsigned w = 0; w < words0_; ++w) {
            changed |= q[w] != src[w];
            q[w] = src[w];
          }
        }
        if (changed && fanout)
          for (const auto *k = wake0_; k != wake0End_; ++k)
            comb.markWordUnchecked(k->first, k->second);
      }
    }
    if (fanout) {
      *marks0_ = 0;
      fusedStale_ = !go || r;
    }
    if (probeBound_) {
      for (const std::size_t k : pendingLanes_)
        pending_[k] = static_cast<char>(go);
      // Lanes a consumer bound need the flags at every edge: re-arm the
      // visit bit so the next edge visits again.
      if (fanout)
        *fusedPending_ |= fusedPendingMask_;
    }
  }


  // Diagnostic/helper reset of the consumed-in-place dirty bitmap; generated
  // code never calls this (the wake walks clear as they consume).
  void clearDirty() { dirty_.assign(loop_word_count(q_.size()), 0); }

  // Probe/trace write-intent bindings: stable addresses for lane i's pending
  // flag and sampled next value (mirror pycReg::pending/qNext). pending_
  // stores char with values exactly 0/1; bool has the same object
  // representation on the Itanium ABI and consumers only test truthiness.
  bool *lane_pending(std::size_t i) {
    if (!pendingSeen_[i]) {
      pendingSeen_[i] = 1;
      pendingLanes_.push_back(i);
      probeBound_ = true;
      pendingBase_ = pendingLanes_.data();
      pendingCount_ = pendingLanes_.size();
      if (fusedPending_ != nullptr)
        *fusedPending_ |= fusedPendingMask_;
    }
    return reinterpret_cast<bool *>(&pending_[i]);
  }
  // Write-intent data for lane i: the lane's own q storage. Callers
  // reinterpret it as Wire<W> (Bits is standard-layout with words_ as its
  // only member); it is read after commit, when q holds the written value.
  void *lane_write_data(std::size_t i) { return q_[i]; }

private:
  // One-word lanes that fit a single dirty word: the walk needs no width or
  // block bookkeeping, just the source table selected once by the caller.
  void commit_one_word(const std::uint64_t *const *src) {
    std::uint64_t *const *const qp = q_.data();
    const char *const narrow = narrow_.data();
    std::uint64_t mask = 0;
    for (std::size_t i = 0; i < n_; ++i) {
      const bool nw = narrow[i] != 0;
      const std::uint64_t v = detail::lane_ld(src[i], nw);
      mask |= static_cast<std::uint64_t>(detail::lane_st(qp[i], v, nw)) << i;
    }
    dirty_[0] |= mask;
  }

  void commit_one_word_marked(std::uint64_t bits,
                              const std::uint64_t *const *src) {
    std::uint64_t *const *const qp = q_.data();
    const char *const narrow = narrow_.data();
    std::uint64_t mask = 0;
    while (bits != 0) {
      const unsigned bit = static_cast<unsigned>(__builtin_ctzll(bits));
      bits &= bits - 1;
      const bool nw = narrow[bit] != 0;
      const std::uint64_t v = detail::lane_ld(src[bit], nw);
      mask |= static_cast<std::uint64_t>(detail::lane_st(qp[bit], v, nw)) << bit;
    }
    dirty_[0] |= mask;
  }

  // Wide lanes or more than one dirty word: source table selected once,
  // outside the lane loop. Out of line so the walks above keep their hot
  // path free of the general walk's register pressure.
  __attribute__((noinline)) void commit_general(bool r) {
    const std::uint64_t *const *const src = r ? init_.data() : d_.data();
    std::uint64_t *const *const qp = q_.data();
    const unsigned *const words = words_.data();
    const char *const narrow = narrow_.data();
    for (std::size_t base = 0; base < n_; base += 64) {
      const std::size_t end = (base + 64 < n_) ? base + 64 : n_;
      std::uint64_t mask = 0;
      for (std::size_t i = base; i < end; ++i) {
        const std::uint64_t *s = src[i];
        std::uint64_t *q = qp[i];
        if (words[i] == 1) {
          const bool nw = narrow[i] != 0;
          mask |= static_cast<std::uint64_t>(
                      detail::lane_st(q, detail::lane_ld(s, nw), nw))
                  << (i - base);
        } else {
          std::uint64_t changed = 0;
          for (unsigned w = 0; w < words[i]; ++w) {
            const std::uint64_t v = s[w];
            changed |= q[w] != v;
            q[w] = v;
          }
          mask |= changed << (i - base);
        }
      }
      or_word(dirty_.data(), base >> 6, mask);
    }
  }

  // `marks` carries real lane bits only: the emitter fills the last mark word
  // with the lane tail mask instead of ~0, so no set bit can index past the
  // lane tables and the walk needs no bounds check.
  __attribute__((noinline)) void commit_marked_general(
      const std::uint64_t *marks, std::size_t words, bool r) {
    std::uint64_t *const *const qp = q_.data();
    const std::uint64_t *const *const src = r ? init_.data() : d_.data();
    const unsigned *const laneWords = words_.data();
    const char *const laneNarrow = narrow_.data();
    std::size_t base = 0;
    for (std::size_t w = 0; w < words; ++w) {
      std::uint64_t bits = marks[w];
      std::uint64_t mask = 0;
      while (bits != 0) {
        const unsigned bit = static_cast<unsigned>(__builtin_ctzll(bits));
        bits &= bits - 1;
        const std::size_t i = base + bit;
        const std::uint64_t *s = src[i];
        std::uint64_t *q = qp[i];
        if (laneWords[i] == 1) {
          const bool nw = laneNarrow[i] != 0;
          mask |= static_cast<std::uint64_t>(
                      detail::lane_st(q, detail::lane_ld(s, nw), nw))
                  << bit;
        } else {
          std::uint64_t changed = 0;
          for (unsigned k = 0; k < laneWords[i]; ++k) {
            const std::uint64_t v = s[k];
            changed |= q[k] != v;
            q[k] = v;
          }
          mask |= changed << bit;
        }
      }
      dirty_[w] |= mask;
      base += 64;
    }
  }

  void mark_pending(char v) {
    const std::size_t *const lanes = pendingBase_;
    for (std::size_t k = 0; k < pendingCount_; ++k)
      pending_[lanes[k]] = v;
  }

  void clear_pending() {
    char *const p = pending_.data();
    for (std::size_t i = 0; i < pending_.size(); ++i)
      p[i] = 0;
  }

  void drop_pending() {
    pendingValid_ = false;
    // commit() is gated by pendingValid_ alone: only a probe bound to a lane
    // reads the dropped flags, so an unbound loop skips the clear.
    if (!pendingLanes_.empty())
      clear_pending();
  }

  std::vector<std::uint64_t *> q_;
  std::vector<std::uint64_t *> d_;
  std::vector<const std::uint64_t *> init_;
  std::vector<unsigned> words_;
  std::vector<char> narrow_;  // lane storage is one byte (width <= 8)
  std::vector<std::uint64_t> qStore_;
  std::vector<std::size_t> laneOff_;
  std::vector<char> pending_;
  std::vector<std::size_t> pendingLanes_;  // lanes bound via lane_pending()
  std::vector<char> pendingSeen_;
  std::vector<std::uint64_t> dirty_;
  bool pendingValid_ = false;  // compute ran, commit still owes this edge
  std::size_t n_ = 0;
  std::size_t pendingCount_ = 0;
  const std::size_t *pendingBase_ = nullptr;
  bool oneWord_ = false;  // one dirty word, every lane one word wide
  std::uint64_t *fusedMarks_ = nullptr;
  const std::pair<unsigned, std::uint64_t> *fusedAlways_ = nullptr;
  unsigned fusedAlwaysCount_ = 0;
  FusedWake fusedWake_{};
  std::vector<FusedWake::Head> wakeHeads_;  // per lane, set by set_fused_commit
};

// Width-erased DelayLoop: lanes of different widths share one loop (the
// emitter groups by clock and depth only). Per-lane depth and width vary,
// so stage rings, sampled and qNext are per-lane word vectors of
// lane.words entries; tap reads build a Wire<W> on the fly via the
// explicit template argument the emitter knows.
class DelayLoop : public BaseLoop {
public:
  struct Lane {
    std::uint64_t *q;
    std::uint64_t *d;
    Wire<1> *rst;
    Wire<1> *en;
    const std::uint64_t *init;
    unsigned depth;  // verifier-guaranteed > 1
    unsigned words;  // ceil(width / 64)
    bool narrow;     // one-byte storage (width <= 8): pointers address bytes

    Lane() : q(nullptr), d(nullptr), rst(nullptr), en(nullptr), init(nullptr), depth(0), words(0), narrow(false) {}
    Lane(std::uint64_t *q_, std::uint64_t *d_, Wire<1> *rst_, Wire<1> *en_,
         const std::uint64_t *init_, unsigned depth_, unsigned words_)
        : q(q_), d(d_), rst(rst_), en(en_), init(init_), depth(depth_),
          words(words_), narrow(false) {}
    Lane(std::uint8_t *q_, std::uint8_t *d_, Wire<1> *rst_, Wire<1> *en_,
         const std::uint8_t *init_, unsigned depth_, unsigned words_)
        : q(reinterpret_cast<std::uint64_t *>(q_)),
          d(reinterpret_cast<std::uint64_t *>(d_)), rst(rst_), en(en_),
          init(reinterpret_cast<const std::uint64_t *>(init_)), depth(depth_),
          words(words_), narrow(true) {
      assert(words_ == 1 && "narrow lanes are one word wide");
    }

    // Word w of d / init as a plain value (narrow lanes read their byte).
    std::uint64_t d_word(unsigned w) const {
      return narrow ? std::uint64_t{reinterpret_cast<const std::uint8_t *>(d)[w]} : d[w];
    }
    std::uint64_t init_word(unsigned w) const {
      return narrow ? std::uint64_t{reinterpret_cast<const std::uint8_t *>(init)[w]}
                    : init[w];
    }
  };

  void add_lanes(std::initializer_list<Lane> lanes) {
    for (const Lane &lane : lanes) {
      if (!lanes_.empty() && (lane.rst != lanes_.front().rst ||
                              lane.en != lanes_.front().en))
        sharedCtrl_ = false;
      lanes_.push_back(lane);
      stages_.emplace_back(std::size_t(lane.depth) * lane.words, 0);
      head_.push_back(0);
      sampled_.emplace_back(lane.words, 0);
      qNext_.emplace_back(lane.words, 0);
      pendingReset_.push_back(0);
      pending_.push_back(0);
    }
    dirty_.assign(loop_word_count(lanes_.size()), 0);
    advanced_.assign(loop_word_count(lanes_.size()), 0);
  }

  std::size_t size() const { return lanes_.size(); }

  // Same single verb as RegLoop: the level decides the edge, so a tick that
  // reports the falling level keeps the stored level honest for the next one.
  void compute(bool clkNow) {
    if (__builtin_expect(!rise(clkNow), 1)) {
      clear_pending();
      return;
    }
    if (sharedCtrl_) {
      compute_rise(lanes_[0].rst->toBool());
      return;
    }
    const std::size_t n = lanes_.size();
    for (std::size_t i = 0; i < n; ++i) {
      const Lane &lane = lanes_[i];
      const bool r = lane.rst->toBool();
      const bool e = lane.en->toBool();
      pendingReset_[i] = r;
      pending_[i] = static_cast<char>(r | e);
      if (r) {
        for (unsigned w = 0; w < lane.words; ++w)
          qNext_[i][w] = lane.init_word(w);
      } else if (e) {
        for (unsigned w = 0; w < lane.words; ++w)
          sampled_[i][w] = lane.d_word(w);
        const std::uint64_t *stage =
            stages_[i].data() + std::size_t(next_head(i, lane.depth)) * lane.words;
        for (unsigned w = 0; w < lane.words; ++w)
          qNext_[i][w] = stage[w];
      }
    }
  }

  // Reset-hoisted entry points shared with the RegLoop dispatch.
  void compute_fast(bool clkNow) {
    if (__builtin_expect(!rise(clkNow), 1)) {
      clear_pending();
      return;
    }
    compute_rise(false);
  }

  void compute_reset(bool clkNow) {
    if (__builtin_expect(!rise(clkNow), 1)) {
      clear_pending();
      return;
    }
    compute_rise(true);
  }

  void compute_rise(bool r) {
    const std::size_t n = lanes_.size();
    if (r) {
      for (std::size_t i = 0; i < n; ++i) {
        const Lane &lane = lanes_[i];
        pendingReset_[i] = 1;
        pending_[i] = 1;
        for (unsigned w = 0; w < lane.words; ++w)
          qNext_[i][w] = lane.init_word(w);
      }
      return;
    }
    if (sharedCtrl_) {
      const bool e = lanes_[0].en->toBool();
      for (std::size_t i = 0; i < n; ++i) {
        const Lane &lane = lanes_[i];
        pendingReset_[i] = 0;
        pending_[i] = static_cast<char>(e);
        if (e) {
          for (unsigned w = 0; w < lane.words; ++w)
            sampled_[i][w] = lane.d_word(w);
          const std::uint64_t *stage =
              stages_[i].data() +
              std::size_t(next_head(i, lane.depth)) * lane.words;
          for (unsigned w = 0; w < lane.words; ++w)
            qNext_[i][w] = stage[w];
        }
      }
      return;
    }
    for (std::size_t i = 0; i < n; ++i) {
      const Lane &lane = lanes_[i];
      const bool e = lane.en->toBool();
      pendingReset_[i] = 0;
      pending_[i] = static_cast<char>(e);
      if (e) {
        for (unsigned w = 0; w < lane.words; ++w)
          sampled_[i][w] = lane.d_word(w);
        const std::uint64_t *stage =
            stages_[i].data() +
            std::size_t(next_head(i, lane.depth)) * lane.words;
        for (unsigned w = 0; w < lane.words; ++w)
          qNext_[i][w] = stage[w];
      }
    }
  }

  struct CommitResult {
    const std::vector<std::uint64_t> &tailDirty;
    const std::vector<std::uint64_t> &advanced;
  };

  CommitResult commit() {
    const std::size_t n = lanes_.size();
    zero_words(dirty_);
    zero_words(advanced_);
    for (std::size_t i = 0; i < n; ++i) {
      if (__builtin_expect(pending_[i] != 0, 0)) {
        const Lane &lane = lanes_[i];
        std::uint64_t *q = lane.q;
        const std::uint64_t *next = qNext_[i].data();
        bool changed = false;
        if (lane.narrow) {
          changed = detail::lane_st(q, next[0], true);
        } else {
          for (unsigned w = 0; w < lane.words; ++w) {
            changed |= q[w] != next[w];
            q[w] = next[w];
          }
        }
        if (pendingReset_[i]) {
          for (unsigned s = 0; s < lane.depth; ++s)
            for (unsigned w = 0; w < lane.words; ++w)
              stages_[i][std::size_t(s) * lane.words + w] = lane.init_word(w);
          head_[i] = 0;
        } else {
          std::uint64_t *stage =
              stages_[i].data() + std::size_t(head_[i]) * lane.words;
          for (unsigned w = 0; w < lane.words; ++w)
            stage[w] = sampled_[i][w];
          head_[i] = next_head(i, lane.depth);
        }
        pending_[i] = 0;
        mark_bit(advanced_.data(), i);
        if (changed)
          mark_bit(dirty_.data(), i);
      }
    }
    return CommitResult{dirty_, advanced_};
  }

  bool *lane_pending(std::size_t i) {
    return reinterpret_cast<bool *>(&pending_[i]);
  }
  // Per-lane segment of lane.words uint64_t entries; callers reinterpret it as
  // Wire<W> (Bits is standard-layout with words_ as its only member). A
  // narrow Wire<W> reads the low byte of entry 0 (little-endian host, enforced
  // in pyc_bits.hpp), which holds the zero-extended value.
  void *lane_qnext_raw(std::size_t i) { return qNext_[i].data(); }

  // Committed tap read for lane i (mirror pycDelayLine::tap); the
  // emitter passes the width it knows as an explicit template argument.
  template <unsigned Width>
  Wire<Width> lane_tap(std::size_t i, unsigned depth) const {
    Wire<Width> out;
    tapWords(i, depth, out);
    return out;
  }

  // tap_next for per-tap _qNext wires: recompute exactly like
  // pycDelayLine::tap_next for lane i.
  template <unsigned Width>
  Wire<Width> lane_tap_next(std::size_t i, unsigned depth) const {
    const Lane &lane = lanes_[i];
    if (pendingReset_[i]) {
      Wire<Width> out;
      for (unsigned w = 0; w < lane.words; ++w)
        out.setWord(w, lane.init_word(w));
      return out;
    }
    if (!pending_[i])
      return lane_tap<Width>(i, depth);
    if (depth == 1) {
      Wire<Width> out;
      for (unsigned w = 0; w < lane.words; ++w)
        out.setWord(w, sampled_[i][w]);
      return out;
    }
    return lane_tap<Width>(i, depth - 1);
  }

private:
  template <unsigned Width>
  void tapWords(std::size_t i, unsigned depth, Wire<Width> &out) const {
    const Lane &lane = lanes_[i];
    // Caller passes 1..Depth (verifier-guaranteed); ring layout matches
    // pycDelayLine::stages/head.
    unsigned idx = head_[i] + lane.depth - depth;
    if (idx >= lane.depth)
      idx -= lane.depth;
    const std::uint64_t *stage =
        stages_[i].data() + std::size_t(idx) * lane.words;
    for (unsigned w = 0; w < lane.words; ++w)
      out.setWord(w, stage[w]);
  }
  unsigned next_head(std::size_t i, unsigned depth) const {
    unsigned h = head_[i] + 1u;
    return h == depth ? 0u : h;
  }
  static void zero_words(std::vector<std::uint64_t> &v) {
    for (std::size_t i = 0; i < v.size(); ++i)
      v[i] = 0;
  }
  void clear_pending() {
    char *const p = pending_.data();
    for (std::size_t i = 0; i < pending_.size(); ++i)
      p[i] = 0;
  }

  std::vector<Lane> lanes_;
  std::vector<std::vector<std::uint64_t>> stages_;
  std::vector<unsigned> head_;
  std::vector<std::vector<std::uint64_t>> sampled_;
  std::vector<std::vector<std::uint64_t>> qNext_;
  std::vector<char> pending_;       // 0/1, stable address via lane_pending
  std::vector<char> pendingReset_;  // 0/1
  std::vector<std::uint64_t> dirty_;
  std::vector<std::uint64_t> advanced_;
  bool sharedCtrl_ = true;  // all lanes share one rst and one en pointer
};

}  // namespace pyc::cpp
