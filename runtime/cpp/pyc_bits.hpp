#pragma once

#include <array>
#include <cstdint>
#include <initializer_list>
#include <limits>
#include <type_traits>

// Narrow-storage layout (PYC_BITS_NARROW, default on): Bits<W> with W <= 8
// keeps its single word in one byte instead of a full uint64_t. The public
// word API (word/setWord/value) still speaks uint64_t, so only code that takes
// data() as a raw uint64_t* sees the difference (RegLoop/DelayLoop lanes,
// InputFingerprint). Define PYC_BITS_NARROW=0 to get the 8-byte layout back.
#ifndef PYC_BITS_NARROW
#define PYC_BITS_NARROW 1
#endif

#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
#error "pyc runtime assumes a little-endian host (raw word reinterpretation)"
#endif

#if defined(__GNUC__) || defined(__clang__)
#define PYC_UNLIKELY(x) (__builtin_expect(!!(x), 0))
#else
#define PYC_UNLIKELY(x) (!!(x))
#endif

#if defined(__aarch64__) || defined(_M_ARM64)
#include <arm_neon.h>
#define PYC_SIMD_NEON 1
#endif

namespace pyc::cpp {

// ---------------------------------------------------------------------------
// NEON helpers (compile to nothing on non-ARM)
// ---------------------------------------------------------------------------
namespace simd {

#if PYC_SIMD_NEON
inline void bitwise_and(std::uint64_t *dst, const std::uint64_t *a,
                        const std::uint64_t *b, unsigned nWords) {
  unsigned i = 0;
  for (; i + 2 <= nWords; i += 2) {
    uint64x2_t va = vld1q_u64(a + i);
    uint64x2_t vb = vld1q_u64(b + i);
    vst1q_u64(dst + i, vandq_u64(va, vb));
  }
  for (; i < nWords; i++)
    dst[i] = a[i] & b[i];
}

inline void bitwise_or(std::uint64_t *dst, const std::uint64_t *a,
                       const std::uint64_t *b, unsigned nWords) {
  unsigned i = 0;
  for (; i + 2 <= nWords; i += 2) {
    uint64x2_t va = vld1q_u64(a + i);
    uint64x2_t vb = vld1q_u64(b + i);
    vst1q_u64(dst + i, vorrq_u64(va, vb));
  }
  for (; i < nWords; i++)
    dst[i] = a[i] | b[i];
}

inline void bitwise_xor(std::uint64_t *dst, const std::uint64_t *a,
                        const std::uint64_t *b, unsigned nWords) {
  unsigned i = 0;
  for (; i + 2 <= nWords; i += 2) {
    uint64x2_t va = vld1q_u64(a + i);
    uint64x2_t vb = vld1q_u64(b + i);
    vst1q_u64(dst + i, veorq_u64(va, vb));
  }
  for (; i < nWords; i++)
    dst[i] = a[i] ^ b[i];
}

inline void bitwise_not(std::uint64_t *dst, const std::uint64_t *a,
                        unsigned nWords) {
  unsigned i = 0;
  for (; i + 2 <= nWords; i += 2) {
    uint64x2_t va = vld1q_u64(a + i);
    vst1q_u64(dst + i, vmvnq_u8(vreinterpretq_u8_u64(va)));
  }
  for (; i < nWords; i++)
    dst[i] = ~a[i];
}

inline bool bitwise_eq(const std::uint64_t *a, const std::uint64_t *b,
                       unsigned nWords) {
  unsigned i = 0;
  for (; i + 2 <= nWords; i += 2) {
    uint64x2_t va = vld1q_u64(a + i);
    uint64x2_t vb = vld1q_u64(b + i);
    uint64x2_t cmp = vceqq_u64(va, vb);
    if (vgetq_lane_u64(cmp, 0) != ~std::uint64_t{0} ||
        vgetq_lane_u64(cmp, 1) != ~std::uint64_t{0})
      return false;
  }
  for (; i < nWords; i++)
    if (a[i] != b[i])
      return false;
  return true;
}

// Bitwise select: dst[i] = mask[i] ? a[i] : b[i]  (per-bit)
inline void bitwise_sel(std::uint64_t *dst, const std::uint64_t *mask,
                        const std::uint64_t *a, const std::uint64_t *b,
                        unsigned nWords) {
  unsigned i = 0;
  for (; i + 2 <= nWords; i += 2) {
    uint64x2_t vm = vld1q_u64(mask + i);
    uint64x2_t va = vld1q_u64(a + i);
    uint64x2_t vb = vld1q_u64(b + i);
    vst1q_u64(dst + i,
              vbslq_u64(vreinterpretq_u64_u8(
                            vreinterpretq_u8_u64(vm)),
                        va, vb));
  }
  for (; i < nWords; i++)
    dst[i] = (a[i] & mask[i]) | (b[i] & ~mask[i]);
}
#endif

} // namespace simd

template <unsigned Width>
class Bits {
public:
  static_assert(Width > 0, "pyc::cpp::Bits requires Width > 0");

  using word_type = std::uint64_t;
  // Element type of the backing array: wires of 1..8 bits occupy one byte,
  // everything else keeps 64-bit words.
  static constexpr bool kNarrow = (PYC_BITS_NARROW != 0) && Width <= 8;
  using storage_type = std::conditional_t<kNarrow, std::uint8_t, std::uint64_t>;
  static constexpr unsigned kWidth = Width;
  static constexpr unsigned kWordBits = 64;
  static constexpr unsigned kWords = (Width + kWordBits - 1) / kWordBits;

  constexpr Bits() = default;

  constexpr explicit Bits(word_type low) {
    if constexpr (kWords == 1) {
      words_[0] = static_cast<storage_type>(low & topMask());
      return;
    }
    words_.fill(0);
    words_[0] = static_cast<storage_type>(low);
    maskTop();
  }

  constexpr explicit Bits(std::initializer_list<word_type> words) {
    unsigned i = 0;
    for (word_type w : words) {
      if (i >= kWords)
        break;
      words_[i++] = static_cast<storage_type>(w);
    }
    maskTop();
  }

  constexpr word_type value() const { return words_[0]; }
  constexpr bool toBool() const { return (words_[0] & 1u) != 0; }

  constexpr word_type word(unsigned i) const { return (i < kWords) ? static_cast<word_type>(words_[i]) : word_type{0}; }
  constexpr void setWord(unsigned i, word_type w) {
    if (i >= kWords)
      return;
    if (i + 1u == kWords) {
      words_[i] = static_cast<storage_type>(w & topMask());
      return;
    }
    words_[i] = static_cast<storage_type>(w);
  }

  constexpr bool bit(unsigned i) const {
    if (i >= Width)
      return false;
    unsigned wi = i / kWordBits;
    unsigned bi = i % kWordBits;
    return ((word(wi) >> bi) & 1u) != 0;
  }

  // Raw storage. Element type is storage_type (uint8_t for Width <= 8), so
  // callers that need 64-bit words must go through word()/setWord().
  storage_type *data() { return words_.data(); }
  const storage_type *data() const { return words_.data(); }

  static constexpr word_type mask() {
    if constexpr (Width >= 64)
      return ~word_type{0};
    return (word_type{1} << Width) - 1;
  }

  static constexpr Bits ones() {
    Bits out;
    for (unsigned i = 0; i < kWords; i++)
      out.words_[i] = static_cast<storage_type>(~word_type{0});
    out.maskTop();
    return out;
  }

  friend constexpr Bits operator+(Bits a, Bits b) {
    Bits out;
    if constexpr (kWords == 1) {
      out.words_[0] = static_cast<storage_type>((a.words_[0] + b.words_[0]) & topMask());
      return out;
    }
    word_type carry = 0;
    for (unsigned i = 0; i < kWords; i++) {
      unsigned __int128 sum = static_cast<unsigned __int128>(a.words_[i]) + static_cast<unsigned __int128>(b.words_[i]) +
                              static_cast<unsigned __int128>(carry);
      out.words_[i] = static_cast<storage_type>(sum);
      carry = static_cast<word_type>(sum >> 64);
    }
    out.maskTop();
    return out;
  }

  friend constexpr Bits operator-(Bits a, Bits b) {
    Bits out;
    if constexpr (kWords == 1) {
      out.words_[0] = static_cast<storage_type>((a.words_[0] - b.words_[0]) & topMask());
      return out;
    }
    word_type borrow = 0;
    for (unsigned i = 0; i < kWords; i++) {
      unsigned __int128 ai = static_cast<unsigned __int128>(a.words_[i]);
      unsigned __int128 bi = static_cast<unsigned __int128>(b.words_[i]);
      unsigned __int128 diff = ai - bi - static_cast<unsigned __int128>(borrow);
      out.words_[i] = static_cast<storage_type>(diff);
      borrow = (ai < (bi + borrow)) ? 1u : 0u;
    }
    out.maskTop();
    return out;
  }

  friend inline Bits operator*(Bits a, Bits b) {
    Bits out;
    if constexpr (kWords == 1) {
      out.words_[0] = static_cast<storage_type>((a.words_[0] * b.words_[0]) & topMask());
      return out;
    }
    out.words_.fill(0);
    for (unsigned i = 0; i < kWords; i++) {
      unsigned __int128 carry = 0;
      for (unsigned j = 0; j + i < kWords; j++) {
        unsigned idx = i + j;
        unsigned __int128 cur = static_cast<unsigned __int128>(out.words_[idx]);
        unsigned __int128 prod = static_cast<unsigned __int128>(a.words_[i]) * static_cast<unsigned __int128>(b.words_[j]);
        unsigned __int128 sum = cur + prod + carry;
        out.words_[idx] = static_cast<storage_type>(sum);
        carry = sum >> 64;
      }
    }
    out.maskTop();
    return out;
  }

  friend Bits operator&(Bits a, Bits b) {
    Bits out;
    if constexpr (kWords == 1) {
      out.words_[0] = static_cast<storage_type>((a.words_[0] & b.words_[0]) & topMask());
      return out;
    }
#if PYC_SIMD_NEON
    if constexpr (kWords >= 2) {
      simd::bitwise_and(out.words_.data(), a.words_.data(), b.words_.data(), kWords);
      out.maskTop();
      return out;
    }
#endif
    for (unsigned i = 0; i < kWords; i++)
      out.words_[i] = static_cast<storage_type>(a.words_[i] & b.words_[i]);
    out.maskTop();
    return out;
  }

  friend Bits operator|(Bits a, Bits b) {
    Bits out;
    if constexpr (kWords == 1) {
      out.words_[0] = static_cast<storage_type>((a.words_[0] | b.words_[0]) & topMask());
      return out;
    }
#if PYC_SIMD_NEON
    if constexpr (kWords >= 2) {
      simd::bitwise_or(out.words_.data(), a.words_.data(), b.words_.data(), kWords);
      out.maskTop();
      return out;
    }
#endif
    for (unsigned i = 0; i < kWords; i++)
      out.words_[i] = static_cast<storage_type>(a.words_[i] | b.words_[i]);
    out.maskTop();
    return out;
  }

  friend Bits operator^(Bits a, Bits b) {
    Bits out;
    if constexpr (kWords == 1) {
      out.words_[0] = static_cast<storage_type>((a.words_[0] ^ b.words_[0]) & topMask());
      return out;
    }
#if PYC_SIMD_NEON
    if constexpr (kWords >= 2) {
      simd::bitwise_xor(out.words_.data(), a.words_.data(), b.words_.data(), kWords);
      out.maskTop();
      return out;
    }
#endif
    for (unsigned i = 0; i < kWords; i++)
      out.words_[i] = static_cast<storage_type>(a.words_[i] ^ b.words_[i]);
    out.maskTop();
    return out;
  }

  friend Bits operator~(Bits a) {
    Bits out;
    if constexpr (kWords == 1) {
      out.words_[0] = static_cast<storage_type>((~a.words_[0]) & topMask());
      return out;
    }
#if PYC_SIMD_NEON
    if constexpr (kWords >= 2) {
      simd::bitwise_not(out.words_.data(), a.words_.data(), kWords);
      out.maskTop();
      return out;
    }
#endif
    for (unsigned i = 0; i < kWords; i++)
      out.words_[i] = static_cast<storage_type>(~a.words_[i]);
    out.maskTop();
    return out;
  }

  friend bool operator==(Bits a, Bits b) {
    if constexpr (kWords == 1)
      return a.words_[0] == b.words_[0];
#if PYC_SIMD_NEON
    if constexpr (kWords >= 2)
      return simd::bitwise_eq(a.words_.data(), b.words_.data(), kWords);
#endif
    for (unsigned i = 0; i < kWords; i++) {
      if (a.words_[i] != b.words_[i])
        return false;
    }
    return true;
  }

  friend bool operator!=(Bits a, Bits b) { return !(a == b); }

  friend constexpr bool operator<(Bits a, Bits b) {
    if constexpr (kWords == 1)
      return a.words_[0] < b.words_[0];
    for (unsigned i = 0; i < kWords; i++) {
      unsigned idx = (kWords - 1u) - i;
      if (a.words_[idx] < b.words_[idx])
        return true;
      if (a.words_[idx] > b.words_[idx])
        return false;
    }
    return false;
  }

  friend constexpr bool operator>(Bits a, Bits b) { return b < a; }
  friend constexpr bool operator<=(Bits a, Bits b) { return !(b < a); }
  friend constexpr bool operator>=(Bits a, Bits b) { return !(a < b); }

private:
  static constexpr word_type topMask() {
    if constexpr ((Width % kWordBits) == 0)
      return ~word_type{0};
    return (word_type{1} << (Width % kWordBits)) - 1;
  }

  constexpr void maskTop() { words_[kWords - 1] = static_cast<storage_type>(words_[kWords - 1] & topMask()); }

  std::array<storage_type, kWords> words_{};
};

template <unsigned Width>
using Wire = Bits<Width>;

// SIMD-accelerated MUX: returns sel ? a : b (branch-free for wide wires)
template <unsigned Width>
inline Wire<Width> mux(Wire<1> sel, Wire<Width> a, Wire<Width> b) {
#if PYC_SIMD_NEON
  if constexpr (Wire<Width>::kWords >= 2) {
    Wire<Width> out;
    // Broadcast sel to all bits: 0 or all-ones mask
    std::uint64_t smask = sel.toBool() ? ~std::uint64_t{0} : std::uint64_t{0};
    uint64x2_t vm = vdupq_n_u64(smask);
    const auto *pa = a.data();
    const auto *pb = b.data();
    auto *po = out.data();
    unsigned i = 0;
    for (; i + 2 <= Wire<Width>::kWords; i += 2) {
      uint64x2_t va = vld1q_u64(pa + i);
      uint64x2_t vb = vld1q_u64(pb + i);
      vst1q_u64(po + i, vbslq_u64(vm, va, vb));
    }
    for (; i < Wire<Width>::kWords; i++)
      po[i] = sel.toBool() ? pa[i] : pb[i];
    return out;
  }
#endif
  return sel.toBool() ? a : b;
}

template <unsigned Width, std::size_t N>
inline void appendPackedWireWords(std::array<std::uint64_t, N> &dst, std::size_t &offset, Wire<Width> v) {
  for (unsigned i = 0; i < Wire<Width>::kWords; ++i)
    dst[offset++] = v.word(i);
}

template <unsigned Width>
constexpr std::int64_t asSigned(Wire<Width> v) {
  static_assert(Width > 0 && Width <= 64, "asSigned supports widths 1..64");
  if constexpr (Width == 64) {
    return static_cast<std::int64_t>(v.value());
  } else {
    std::uint64_t x = v.value();
    std::uint64_t signBit = std::uint64_t{1} << (Width - 1);
    if (x & signBit)
      x |= (~std::uint64_t{0}) << Width;
    return static_cast<std::int64_t>(x);
  }
}

template <unsigned Width>
constexpr Wire<Width> shl(Wire<Width> v, unsigned amount) {
  if (amount == 0)
    return v;
  if (amount >= Width)
    return Wire<Width>(0);

  if constexpr (Wire<Width>::kWords == 1)
    return Wire<Width>(v.value() << amount);
  Wire<Width> out;
  unsigned wordShift = amount / Wire<Width>::kWordBits;
  unsigned bitShift = amount % Wire<Width>::kWordBits;
  for (unsigned i = 0; i < Wire<Width>::kWords; i++) {
    unsigned dst = (Wire<Width>::kWords - 1u) - i;
    std::uint64_t w = 0;
    if (dst >= wordShift) {
      unsigned src = dst - wordShift;
      w = v.word(src) << bitShift;
      if (bitShift != 0 && src > 0)
        w |= (v.word(src - 1) >> (64u - bitShift));
    }
    out.setWord(dst, w);
  }
  return out;
}

template <unsigned Width>
constexpr Wire<Width> lshr(Wire<Width> v, unsigned amount) {
  if (amount == 0)
    return v;
  if (amount >= Width)
    return Wire<Width>(0);

  if constexpr (Wire<Width>::kWords == 1)
    return Wire<Width>(v.value() >> amount);
  Wire<Width> out;
  unsigned wordShift = amount / Wire<Width>::kWordBits;
  unsigned bitShift = amount % Wire<Width>::kWordBits;
  for (unsigned dst = 0; dst < Wire<Width>::kWords; dst++) {
    std::uint64_t w = 0;
    unsigned src = dst + wordShift;
    if (src < Wire<Width>::kWords) {
      w = v.word(src) >> bitShift;
      if (bitShift != 0 && (src + 1) < Wire<Width>::kWords)
        w |= (v.word(src + 1) << (64u - bitShift));
    }
    out.setWord(dst, w);
  }
  return out;
}

template <unsigned Width>
constexpr Wire<Width> ashr(Wire<Width> v, unsigned amount) {
  if (amount == 0)
    return v;
  if (amount >= Width)
    return v.bit(Width - 1) ? Wire<Width>::ones() : Wire<Width>(0);

  Wire<Width> out = lshr<Width>(v, amount);
  if (!v.bit(Width - 1))
    return out;
  // Negative: fill high bits with 1.
  unsigned fillFrom = Width - amount;
  Wire<Width> fill = shl<Width>(Wire<Width>::ones(), fillFrom);
  return out | fill;
}

namespace detail {

template <unsigned Width>
constexpr bool isZero(Wire<Width> v) {
  for (unsigned i = 0; i < Wire<Width>::kWords; i++) {
    if (v.word(i) != 0u)
      return false;
  }
  return true;
}

template <unsigned Width>
constexpr bool isAllOnes(Wire<Width> v) {
  for (unsigned i = 0; i < Width; i++) {
    if (!v.bit(i))
      return false;
  }
  return true;
}

template <unsigned Width>
constexpr bool isMinSigned(Wire<Width> v) {
  if (!v.bit(Width - 1))
    return false;
  for (unsigned i = 0; i + 1 < Width; i++) {
    if (v.bit(i))
      return false;
  }
  return true;
}

template <unsigned Width>
constexpr Wire<Width> negate(Wire<Width> v) {
  return (~v) + Wire<Width>(1);
}

template <unsigned Width>
constexpr Wire<Width> setBit(Wire<Width> v, unsigned idx) {
  if (idx >= Width)
    return v;
  return v | shl<Width>(Wire<Width>(1), idx);
}

template <unsigned Width>
constexpr void udivrem(Wire<Width> numer, Wire<Width> denom, Wire<Width> &quot, Wire<Width> &rem) {
  quot = Wire<Width>(0);
  rem = Wire<Width>(0);
  if (isZero(denom))
    return;

  for (unsigned i = Width; i > 0; --i) {
    unsigned bit = i - 1;
    rem = shl<Width>(rem, 1);
    if (numer.bit(bit))
      rem = rem | Wire<Width>(1);
    if (rem >= denom) {
      rem = rem - denom;
      quot = setBit(quot, bit);
    }
  }
}

} // namespace detail

template <unsigned Width>
constexpr Wire<Width> udiv(Wire<Width> a, Wire<Width> b) {
  if (detail::isZero(b))
    return Wire<Width>(0);
  if constexpr (Width <= 64)
    return Wire<Width>(a.value() / b.value());
  Wire<Width> q;
  Wire<Width> r;
  detail::udivrem<Width>(a, b, q, r);
  return q;
}

template <unsigned Width>
constexpr Wire<Width> urem(Wire<Width> a, Wire<Width> b) {
  if (detail::isZero(b))
    return Wire<Width>(0);
  if constexpr (Width <= 64)
    return Wire<Width>(a.value() % b.value());
  Wire<Width> q;
  Wire<Width> r;
  detail::udivrem<Width>(a, b, q, r);
  return r;
}

template <unsigned Width>
constexpr Wire<Width> sdiv(Wire<Width> a, Wire<Width> b) {
  if (detail::isZero(b))
    return Wire<Width>(0);
  // Two's-complement overflow: MIN_INT / -1 -> MIN_INT.
  if (detail::isMinSigned(a) && detail::isAllOnes(b))
    return a;
  if constexpr (Width <= 64) {
    std::int64_t sa = asSigned<Width>(a);
    std::int64_t sb = asSigned<Width>(b);
    return Wire<Width>(static_cast<std::uint64_t>(sa / sb));
  }

  bool aNeg = a.bit(Width - 1);
  bool bNeg = b.bit(Width - 1);
  Wire<Width> ua = aNeg ? detail::negate(a) : a;
  Wire<Width> ub = bNeg ? detail::negate(b) : b;

  Wire<Width> q;
  Wire<Width> r;
  detail::udivrem<Width>(ua, ub, q, r);
  if (aNeg ^ bNeg)
    q = detail::negate(q);
  return q;
}

template <unsigned Width>
constexpr Wire<Width> srem(Wire<Width> a, Wire<Width> b) {
  if (detail::isZero(b))
    return Wire<Width>(0);
  if (detail::isMinSigned(a) && detail::isAllOnes(b))
    return Wire<Width>(0);
  if constexpr (Width <= 64) {
    std::int64_t sa = asSigned<Width>(a);
    std::int64_t sb = asSigned<Width>(b);
    return Wire<Width>(static_cast<std::uint64_t>(sa % sb));
  }

  bool aNeg = a.bit(Width - 1);
  bool bNeg = b.bit(Width - 1);
  Wire<Width> ua = aNeg ? detail::negate(a) : a;
  Wire<Width> ub = bNeg ? detail::negate(b) : b;

  Wire<Width> q;
  Wire<Width> r;
  detail::udivrem<Width>(ua, ub, q, r);
  if (aNeg)
    r = detail::negate(r);
  return r;
}

namespace detail {

template <unsigned... Ws>
struct SumWidth;

template <>
struct SumWidth<> {
  static constexpr unsigned value = 0;
};

template <unsigned W0, unsigned... Rest>
struct SumWidth<W0, Rest...> {
  static constexpr unsigned value = W0 + SumWidth<Rest...>::value;
};

} // namespace detail

template <unsigned OutWidth, unsigned InWidth>
constexpr Wire<OutWidth> trunc(Wire<InWidth> v) {
  static_assert(OutWidth <= InWidth, "trunc requires OutWidth <= InWidth");
  if constexpr (OutWidth <= 64 && InWidth <= 64)
    return Wire<OutWidth>(v.value());
  Wire<OutWidth> out;
  for (unsigned i = 0; i < Wire<OutWidth>::kWords; i++)
    out.setWord(i, v.word(i));
  return out;
}

template <unsigned OutWidth, unsigned InWidth>
constexpr Wire<OutWidth> zext(Wire<InWidth> v) {
  static_assert(OutWidth >= InWidth, "zext requires OutWidth >= InWidth");
  if constexpr (OutWidth <= 64 && InWidth <= 64)
    return Wire<OutWidth>(v.value());
  Wire<OutWidth> out;
  for (unsigned i = 0; i < Wire<OutWidth>::kWords; i++)
    out.setWord(i, v.word(i));
  return out;
}

template <unsigned OutWidth, unsigned InWidth>
constexpr Wire<OutWidth> sext(Wire<InWidth> v) {
  static_assert(OutWidth >= InWidth, "sext requires OutWidth >= InWidth");

  if constexpr (OutWidth <= 64 && InWidth <= 64) {
    std::uint64_t x = v.value();
    if constexpr (OutWidth > InWidth) {
      if ((x >> (InWidth - 1u)) & 1u)
        x |= ((OutWidth >= 64) ? ~std::uint64_t{0}
                               : ((std::uint64_t{1} << OutWidth) - 1)) &
             ~((std::uint64_t{1} << InWidth) - 1);
    }
    return Wire<OutWidth>(x);
  }
  Wire<OutWidth> out;
  for (unsigned i = 0; i < Wire<OutWidth>::kWords; i++)
    out.setWord(i, v.word(i));

  if (!v.bit(InWidth - 1))
    return out;

  // Fill above the sign bit with 1s.
  unsigned signWord = (InWidth - 1) / Wire<OutWidth>::kWordBits;
  unsigned signBit = (InWidth - 1) % Wire<OutWidth>::kWordBits;
  if (signBit < Wire<OutWidth>::kWordBits - 1)
    out.setWord(signWord, out.word(signWord) | ((~std::uint64_t{0}) << (signBit + 1u)));
  for (unsigned i = signWord + 1; i < Wire<OutWidth>::kWords; i++)
    out.setWord(i, ~std::uint64_t{0});
  return out;
}

template <unsigned OutWidth, unsigned InWidth>
constexpr Wire<OutWidth> extract(Wire<InWidth> v, unsigned lsb) {
  if constexpr (InWidth <= 64 && OutWidth <= 64) {
    std::uint64_t x = (lsb >= InWidth) ? 0 : (v.value() >> lsb);
    return Wire<OutWidth>(x);
  }
  return trunc<OutWidth, InWidth>(lshr<InWidth>(v, lsb));
}

template <unsigned A>
constexpr Wire<A> concat(Wire<A> a) {
  return a;
}

template <unsigned A, unsigned B>
constexpr Wire<A + B> concat(Wire<A> a, Wire<B> b) {
  static_assert(A > 0 && B > 0, "concat inputs must be non-zero width");
  if constexpr (A + B <= 64)
    return Wire<A + B>((a.value() << B) | b.value());
  Wire<A + B> aa = zext<A + B, A>(a);
  Wire<A + B> bb = zext<A + B, B>(b);
  return shl<A + B>(aa, B) | bb;
}

template <unsigned A, unsigned B, unsigned C, unsigned... Rest>
constexpr Wire<A + B + C + detail::SumWidth<Rest...>::value> concat(Wire<A> a, Wire<B> b, Wire<C> c, Wire<Rest>... rest) {
  return concat(a, concat(b, c, rest...));
}

template <unsigned Width>
constexpr bool slt(Wire<Width> a, Wire<Width> b) {
  // Signed-compare via sign-bit flip (two's complement ordering).
  Wire<Width> sign = shl<Width>(Wire<Width>(1), Width - 1u);
  return (a ^ sign) < (b ^ sign);
}

template <unsigned Width>
constexpr Wire<1> eq(Wire<Width> a, Wire<Width> b) {
  return Wire<1>((a == b) ? 1u : 0u);
}

template <unsigned Width>
constexpr Wire<1> ult(Wire<Width> a, Wire<Width> b) {
  return Wire<1>((a < b) ? 1u : 0u);
}

} // namespace pyc::cpp
