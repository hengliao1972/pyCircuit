#pragma once

#include <cassert>
#include <cstdint>
#include <cstring>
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

// Root of the state-loop family (RegLoop / DelayLoop). The only state shared
// by every loop is the previous clock level: edge detection takes the clock
// level from the caller (group counterpart of ClockedElement::rise). Sampling
// and commit stay per-loop -- the two loops intentionally differ in pending
// bookkeeping and commit signatures, so this base is deliberately tiny.
class BaseLoop {
public:
  // Caller-supplied clock level: true exactly on a rising edge.
  bool rise(bool clkNow) {
    const bool isRise = !clkPrev_ && clkNow;
    clkPrev_ = clkNow;
    return isRise;
  }

protected:
  bool clkPrev_ = false;
};

namespace detail {
template <typename T>
inline bool copy_lane_as(std::uint8_t *dst, const std::uint8_t *src) {
  T v, o;
  std::memcpy(&v, src, sizeof(T));
  std::memcpy(&o, dst, sizeof(T));
  if (o == v)
    return false;
  std::memcpy(dst, &v, sizeof(T));
  return true;
}
} // namespace detail

// Copies one lane value and reports whether dst changed.
inline bool copy_lane(std::uint8_t *dst, const std::uint8_t *src, unsigned bytes) {
  switch (bytes) {
  case 1: return detail::copy_lane_as<std::uint8_t>(dst, src);
  case 2: return detail::copy_lane_as<std::uint16_t>(dst, src);
  case 4: return detail::copy_lane_as<std::uint32_t>(dst, src);
  case 8: return detail::copy_lane_as<std::uint64_t>(dst, src);
  default: {
    bool changed = false;
    for (unsigned k = 0; k < bytes; k += 8)
      changed |= detail::copy_lane_as<std::uint64_t>(dst + k, src + k);
    return changed;
  }
  }
}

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
public:
  struct Lane {
    std::uint8_t *q;
    const std::uint8_t *d;
    Wire<1> *rst;
    Wire<1> *en;
    const std::uint8_t *init;
    unsigned bytes;  // storage size of one lane value

    template <typename T>
    Lane(T *q, const T *d, Wire<1> *rst, Wire<1> *en, const T *init,
         unsigned words)
        : q(reinterpret_cast<std::uint8_t *>(q)),
          d(reinterpret_cast<const std::uint8_t *>(d)), rst(rst), en(en),
          init(reinterpret_cast<const std::uint8_t *>(init)),
          bytes(static_cast<unsigned>(words * sizeof(T))) {}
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
      bytes_.push_back(lane.bytes);
      laneOff_.push_back(qStore_.size());
      qStore_.resize(qStore_.size() + lane.bytes, 0);
      pending_.push_back(0);
    }
    dirty_.assign(loop_word_count(q_.size()), 0);
    pendingSeen_.assign(q_.size(), 0);
  }

  std::size_t size() const { return q_.size(); }

  // Called on every tick, so the stored level never goes stale even when a
  // falling tick has no uncommitted sample to drop.
  void compute(bool clkNow) {
    if (__builtin_expect(!rise(clkNow), 1)) {
      pendingValid_ = false;
      clear_pending();
      return;
    }
    pendingValid_ = true;
    const std::size_t n = q_.size();
    // One control read per loop (not per lane): qNext stays written for
    // every lane, matching the per-object pycReg sampling order.
    const bool r = rst_->toBool();
    const bool e = en_->toBool();
    const bool go = r | e;
    // Base pointers hoisted out of the walk (same shape as commit()).
    const std::uint8_t *const *const d = d_.data();
    const std::uint8_t *const *const init = init_.data();
    const unsigned *const bytes = bytes_.data();
    const std::size_t *const laneOff = laneOff_.data();
    char *const pending = pending_.data();
    std::uint8_t *const store = qStore_.data();
    for (std::size_t i = 0; i < n; ++i) {
      pending[i] = static_cast<char>(go);
      copy_lane(store + laneOff[i], r ? init[i] : d[i], bytes[i]);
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
    for (std::size_t i = 0; i < n; ++i) {
      if (__builtin_expect(pending_[i] != 0, 0)) {
        if (copy_lane(q_[i], qStore_.data() + laneOff_[i], bytes_[i]))
          mark_bit(dirty_.data(), i);
      }
    }
    return dirty_;
  }

  // Tick-fuse single-phase update: consumed (and cleared) by the wake walk
  // (FusedLaneWake/FlatLaneWake::apply) — see commit().
  std::vector<std::uint64_t> &direct_commit() {
    const std::size_t n = q_.size();
    clkPrev_ = true;
    // One control read per loop; a disabled edge skips the whole lane walk
    // (qNext keeps its last value, exactly as a per-lane `continue` would).
    const bool r = rst_->toBool();
    const bool go = r | en_->toBool();
    if (go) {
      const std::uint8_t *const *const d = d_.data();
      const std::uint8_t *const *const init = init_.data();
      std::uint8_t *const *const qp = q_.data();
      const unsigned *const bytes = bytes_.data();
      for (std::size_t base = 0; base < n; base += 64) {
        const std::size_t end = (base + 64 < n) ? base + 64 : n;
        std::uint64_t mask = 0;
        for (std::size_t i = base; i < end; ++i)
          mask |= static_cast<std::uint64_t>(copy_lane(qp[i], r ? init[i] : d[i], bytes[i]))
                   << (i - base);
        or_word(dirty_.data(), base >> 6, mask);
      }
      // Only lanes a consumer bound via lane_pending() carry write-intent
      // bookkeeping: an untouched probe costs nothing. No qNext mirror: the
      // write data a probe reads is q itself, after this edge.
      for (std::size_t k = 0; k < pendingLanes_.size(); ++k)
        pending_[pendingLanes_[k]] = 1;
    } else {
      for (std::size_t k = 0; k < pendingLanes_.size(); ++k)
        pending_[pendingLanes_[k]] = 0;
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
    clkPrev_ = true;
    const bool r = rst_->toBool();
    const bool go = r | en_->toBool();
    if (go) {
      // Base pointers hoisted out of the walk (same shape as direct_commit()):
      // no per-lane re-addressing of the lane tables.
      const std::uint8_t *const *const d = d_.data();
      const std::uint8_t *const *const init = init_.data();
      std::uint8_t *const *const qp = q_.data();
      const unsigned *const laneBytes = bytes_.data();
      // `marks` carries real lane bits only: the emitter fills the last mark
      // word with the lane tail mask instead of ~0, so no set bit can index
      // past q_.size() and the walk needs no bounds check.
      std::size_t base = 0;
      for (std::size_t w = 0; w < words; ++w) {
        std::uint64_t bits = marks[w];
        std::uint64_t mask = 0;
        while (bits != 0) {
          const unsigned bit = static_cast<unsigned>(__builtin_ctzll(bits));
          bits &= bits - 1;
          const std::size_t i = base + bit;
          mask |= static_cast<std::uint64_t>(copy_lane(qp[i], r ? init[i] : d[i], laneBytes[i]))
                    << bit;
        }
        dirty_[w] |= mask;
        base += 64;
      }
      for (std::size_t k = 0; k < pendingLanes_.size(); ++k)
        pending_[pendingLanes_[k]] = 1;
    } else {
      for (std::size_t k = 0; k < pendingLanes_.size(); ++k)
        pending_[pendingLanes_[k]] = 0;
    }
    return dirty_;
  }

  // Fused single-phase commit driven from a generated table: tick_sample walks
  // one array of loops instead of emitting one gate/mark/commit block per loop.
  struct FusedWake {
    const unsigned *offsets = nullptr;  // lane prefix bounds, entries[lane] range
    const std::pair<unsigned, std::uint64_t> *entries = nullptr;
    unsigned words = 0;      // mark and dirty words
    std::uint64_t valid = 0; // lane bits in the last mark word

    // Same consuming contract as FusedLaneWake::apply, with the table shape
    // carried at run time instead of as template arguments.
    template <typename Comb>
    void apply(std::vector<std::uint64_t> &dirty, Comb &comb) const {
      for (unsigned w = 0; w < words; ++w) {
        std::uint64_t bits =
            dirty[w] & (w + 1 == words ? valid : ~std::uint64_t{0});
        dirty[w] = 0;
        while (bits != 0) {
          const unsigned lane =
              w * 64 + static_cast<unsigned>(__builtin_ctzll(bits));
          bits &= bits - 1;
          for (unsigned k = offsets[lane]; k != offsets[lane + 1]; ++k)
            comb.markWordUnchecked(entries[k].first, entries[k].second);
        }
      }
    }

    // One-word shape: no word loop, no tail-mask select.
    template <typename Comb>
    void apply_one(std::vector<std::uint64_t> &dirty, Comb &comb) const {
      std::uint64_t bits = dirty[0] & valid;
      dirty[0] = 0;
      while (bits != 0) {
        const unsigned lane = static_cast<unsigned>(__builtin_ctzll(bits));
        bits &= bits - 1;
        for (unsigned k = offsets[lane]; k != offsets[lane + 1]; ++k)
          comb.markWordUnchecked(entries[k].first, entries[k].second);
      }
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
  }

  // One body for every fused loop in the generated tick table. A loop without
  // comb fanout has no marks to honor and commits all lanes directly.
  template <typename Comb> void fused_commit(Comb &comb) {
    if (fusedWake_.entries == nullptr) {
      direct_commit();
      return;
    }
    const bool r = rst_->toBool();
    const bool go = r | en_->toBool();
    const bool full = fusedStale_ || r;
    if (go) {
      // Nearly every fused loop fits one mark word; keep that shape free of
      // loops (and of the libc memset a variable-length clear compiles to).
      if (fusedWake_.words == 1) {
        if (full) {
          fusedMarks_[0] = fusedWake_.valid;
        } else {
          for (unsigned i = 0; i < fusedAlwaysCount_; ++i)
            fusedMarks_[0] |= fusedAlways_[i].second;
        }
        fusedWake_.apply_one(direct_commit_marked(fusedMarks_, 1), comb);
        fusedMarks_[0] = 0;
      } else {
        if (full) {
          for (unsigned w = 0; w + 1 < fusedWake_.words; ++w)
            fusedMarks_[w] = ~std::uint64_t{0};
          fusedMarks_[fusedWake_.words - 1] = fusedWake_.valid;
        } else {
          for (unsigned i = 0; i < fusedAlwaysCount_; ++i)
            fusedMarks_[fusedAlways_[i].first] |= fusedAlways_[i].second;
        }
        fusedWake_.apply(direct_commit_marked(fusedMarks_, fusedWake_.words),
                         comb);
        for (unsigned w = 0; w < fusedWake_.words; ++w)
          fusedMarks_[w] = 0;
      }
    } else {
      direct_commit();
      if (fusedWake_.words == 1) {
        fusedMarks_[0] = 0;
      } else {
        for (unsigned w = 0; w < fusedWake_.words; ++w)
          fusedMarks_[w] = 0;
      }
    }
    fusedStale_ = !go || r;
    // Lanes a consumer bound via lane_pending() need the write-intent flags
    // at every edge: re-arm the visit bit so the next edge visits again.
    if (!pendingLanes_.empty())
      *fusedPending_ |= fusedPendingMask_;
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
  void clear_pending() { pending_.assign(q_.size(), 0); }

  std::vector<std::uint8_t *> q_;
  std::vector<const std::uint8_t *> d_;
  Wire<1> *rst_ = nullptr;  // one per loop: lanes are grouped by (clk, rst, en)
  Wire<1> *en_ = nullptr;
  std::vector<const std::uint8_t *> init_;
  std::vector<unsigned> bytes_;
  std::vector<std::uint8_t> qStore_;
  std::vector<std::size_t> laneOff_;
  std::vector<char> pending_;
  std::vector<std::size_t> pendingLanes_;  // lanes bound via lane_pending()
  std::vector<char> pendingSeen_;
  std::vector<std::uint64_t> dirty_;
  bool pendingValid_ = false;  // compute ran, commit still owes this edge
  std::uint64_t *fusedMarks_ = nullptr;
  const std::pair<unsigned, std::uint64_t> *fusedAlways_ = nullptr;
  unsigned fusedAlwaysCount_ = 0;
  FusedWake fusedWake_{};
  bool fusedStale_ = true;
  std::uint64_t *fusedPending_ = nullptr;
  std::uint64_t fusedPendingMask_ = 0;
};

// Width-erased DelayLoop: lanes of different widths share one loop (the
// emitter groups by clock and depth only). Per-lane depth and width vary,
// so stage rings, sampled and qNext are per-lane byte vectors of
// lane.bytes entries; tap reads build a Wire<W> on the fly via the
// explicit template argument the emitter knows.
class DelayLoop : public BaseLoop {
public:
  struct Lane {
    std::uint8_t *q;
    const std::uint8_t *d;
    Wire<1> *rst;
    Wire<1> *en;
    const std::uint8_t *init;
    unsigned depth;  // verifier-guaranteed > 1
    unsigned bytes;  // storage size of one lane value

    template <typename T>
    Lane(T *q, const T *d, Wire<1> *rst, Wire<1> *en, const T *init,
         unsigned depth, unsigned words)
        : q(reinterpret_cast<std::uint8_t *>(q)),
          d(reinterpret_cast<const std::uint8_t *>(d)), rst(rst), en(en),
          init(reinterpret_cast<const std::uint8_t *>(init)), depth(depth),
          bytes(static_cast<unsigned>(words * sizeof(T))) {}
  };

  void add_lanes(std::initializer_list<Lane> lanes) {
    for (const Lane &lane : lanes) {
      if (!lanes_.empty() && (lane.rst != lanes_.front().rst ||
                              lane.en != lanes_.front().en))
        sharedCtrl_ = false;
      lanes_.push_back(lane);
      stages_.emplace_back(std::size_t(lane.depth) * lane.bytes, 0);
      head_.push_back(0);
      sampled_.emplace_back(lane.bytes, 0);
      qNext_.emplace_back(lane.bytes, 0);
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
    const std::size_t n = lanes_.size();
    if (sharedCtrl_) {
      // Uniform rst/en: one read replaces two dependent loads per lane.
      const bool r = lanes_[0].rst->toBool();
      const bool e = lanes_[0].en->toBool();
      const bool go = r | e;
      for (std::size_t i = 0; i < n; ++i) {
        pendingReset_[i] = r;
        pending_[i] = static_cast<char>(go);
        if (go)
          sample_lane(i, r);
      }
      return;
    }
    for (std::size_t i = 0; i < n; ++i) {
      const bool r = lanes_[i].rst->toBool();
      const bool e = lanes_[i].en->toBool();
      pendingReset_[i] = r;
      pending_[i] = static_cast<char>(r | e);
      if (r | e)
        sample_lane(i, r);
    }
  }

  struct CommitResult {
    const std::vector<std::uint64_t> &tailDirty;
    const std::vector<std::uint64_t> &advanced;
  };

  CommitResult commit() {
    const std::size_t n = lanes_.size();
    dirty_.assign(loop_word_count(n), 0);
    advanced_.assign(loop_word_count(n), 0);
    for (std::size_t i = 0; i < n; ++i) {
      if (__builtin_expect(pending_[i] != 0, 0)) {
        const Lane &lane = lanes_[i];
        const bool changed = copy_lane(lane.q, qNext_[i].data(), lane.bytes);
        if (pendingReset_[i]) {
          for (unsigned s = 0; s < lane.depth; ++s)
            std::memcpy(stages_[i].data() + std::size_t(s) * lane.bytes, lane.init,
                        lane.bytes);
          head_[i] = 0;
        } else {
          std::memcpy(stages_[i].data() + std::size_t(head_[i]) * lane.bytes,
                      sampled_[i].data(), lane.bytes);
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
  // Per-lane segment of the lane's storage size; callers reinterpret it as
  // Wire<W> (Bits is standard-layout with words_ as its only member).
  void *lane_qnext_raw(std::size_t i) { return qNext_[i].data(); }

  // Committed tap read for lane i (mirror pycDelayLine::tap); the
  // emitter passes the width it knows as an explicit template argument.
  template <unsigned Width>
  Wire<Width> lane_tap(std::size_t i, unsigned depth) const {
    Wire<Width> out;
    std::memcpy(out.data(), tap_ptr(i, depth), sizeof(Wire<Width>));
    return out;
  }

  // tap_next for per-tap _qNext wires: recompute exactly like
  // pycDelayLine::tap_next for lane i.
  template <unsigned Width>
  Wire<Width> lane_tap_next(std::size_t i, unsigned depth) const {
    const Lane &lane = lanes_[i];
    if (pendingReset_[i]) {
      Wire<Width> out;
      std::memcpy(out.data(), lane.init, sizeof(Wire<Width>));
      return out;
    }
    if (!pending_[i])
      return lane_tap<Width>(i, depth);
    if (depth == 1) {
      Wire<Width> out;
      std::memcpy(out.data(), sampled_[i].data(), sizeof(Wire<Width>));
      return out;
    }
    return lane_tap<Width>(i, depth - 1);
  }

private:
  // qNext for lane i: init on reset, else d when enabled, else the stage
  // about to roll out (exactly the per-object pycDelayLine::sample).
  void sample_lane(std::size_t i, bool r) {
    const Lane &lane = lanes_[i];
    if (r) {
      std::memcpy(qNext_[i].data(), lane.init, lane.bytes);
      return;
    }
    std::memcpy(sampled_[i].data(), lane.d, lane.bytes);
    std::memcpy(qNext_[i].data(), stage_ptr(i, next_head(i, lane.depth)),
                lane.bytes);
  }
  const std::uint8_t *stage_ptr(std::size_t i, unsigned idx) const {
    const Lane &lane = lanes_[i];
    if (idx >= lane.depth)
      idx -= lane.depth;
    return stages_[i].data() + std::size_t(idx) * lane.bytes;
  }
  const std::uint8_t *tap_ptr(std::size_t i, unsigned depth) const {
    const Lane &lane = lanes_[i];
    // Caller passes 1..Depth (verifier-guaranteed); ring layout matches
    // pycDelayLine::stages/head.
    return stage_ptr(i, head_[i] + lane.depth - depth);
  }
  unsigned next_head(std::size_t i, unsigned depth) const {
    unsigned h = head_[i] + 1u;
    return h == depth ? 0u : h;
  }
  void clear_pending() { pending_.assign(lanes_.size(), 0); }

  std::vector<Lane> lanes_;
  std::vector<std::vector<std::uint8_t>> stages_;
  std::vector<unsigned> head_;
  std::vector<std::vector<std::uint8_t>> sampled_;
  std::vector<std::vector<std::uint8_t>> qNext_;
  std::vector<char> pending_;       // 0/1, stable address via lane_pending
  std::vector<char> pendingReset_;  // 0/1
  std::vector<std::uint64_t> dirty_;
  std::vector<std::uint64_t> advanced_;
  bool sharedCtrl_ = true;  // all lanes share one rst and one en pointer
};

}  // namespace pyc::cpp

