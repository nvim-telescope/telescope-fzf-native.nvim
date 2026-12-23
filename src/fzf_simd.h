#ifndef FZF_SIMD_H_
#define FZF_SIMD_H_

#include "fzf.h"
#include "fzf_internal.h"

/* SSE2 and NEON versions of the per candidate scans. Both are baseline on
 * x86-64 and AArch64, so no -march flag or runtime CPU detection is needed.
 * Other targets, and builds with -DFZF_NO_SIMD, use the scalar loops.
 *
 * Strings are not always NUL terminated, so a vector load only happens when
 * all 16 bytes are in bounds. test/harness.c checks each vector function
 * against its `_scalar` version. */

#if !defined(FZF_NO_SIMD)
// __SSE2__ rather than __x86_64__, so 32-bit x86 without -msse2 falls back.
#if defined(__SSE2__) || (defined(_MSC_VER) && defined(_M_X64))
#include <emmintrin.h>
#define FZF_SIMD_SSE2 1
// fzf_first_lane() relies on little endian lane order.
#elif (defined(__aarch64__) || defined(_M_ARM64)) &&                           \
    !defined(__ARM_BIG_ENDIAN) && !defined(__AARCH64EB__)
#include <arm_neon.h>
#define FZF_SIMD_NEON 1
#endif
#endif

#define FZF_SIMD_W 16

#if defined(FZF_SIMD_SSE2)
// fzf_lanes() packs one bit per byte lane.
#define FZF_LANE_BITS 1

static inline uint64_t fzf_lanes(__m128i m) {
  return (unsigned)_mm_movemask_epi8(m);
}

// 0xff in each lane equal to `a` or `b`.
static inline __m128i fzf_eq2(const char *p, unsigned char a, unsigned char b) {
  __m128i v = _mm_loadu_si128((const __m128i *)(const void *)p);
  return _mm_or_si128(_mm_cmpeq_epi8(v, _mm_set1_epi8((char)a)),
                      _mm_cmpeq_epi8(v, _mm_set1_epi8((char)b)));
}

// _mm_movemask_epi8() reads the high bit of each byte, so no compare is needed.
static inline __m128i fzf_high_bits(const char *p) {
  return _mm_loadu_si128((const __m128i *)(const void *)p);
}

// 4 lanes of 4 bytes, set where p[i] == c.
static inline __m128i fzf_eq_i32(const int32_t *p, int32_t c) {
  __m128i v = _mm_loadu_si128((const __m128i *)(const void *)p);
  return _mm_cmpeq_epi32(v, _mm_set1_epi32(c));
}

// One fzf_gap_run() block. Sets h[k] = max(v - k, 0) and c[k] = 0 for 8 cells
// and returns 8 lanes of 2 bytes, set where t[k] == pc.
static inline __m128i fzf_gap_block(const int32_t *t, int16_t *h, int16_t *c,
                                    int32_t pc, int16_t v) {
  const __m128i z = _mm_setzero_si128();
  __m128i s =
      _mm_sub_epi16(_mm_set1_epi16(v), _mm_setr_epi16(0, 1, 2, 3, 4, 5, 6, 7));
  _mm_storeu_si128((__m128i *)(void *)h, _mm_max_epi16(s, z));
  _mm_storeu_si128((__m128i *)(void *)c, z);
  return _mm_packs_epi32(fzf_eq_i32(t, pc), fzf_eq_i32(t + 4, pc));
}

#elif defined(FZF_SIMD_NEON)
// AArch64 has no movemask, so fzf_lanes() narrows each byte lane to 4 bits
// and reads the result as one 64-bit integer.
#define FZF_LANE_BITS 4

static inline uint64_t fzf_lanes(uint8x16_t m) {
  return vget_lane_u64(
      vreinterpret_u64_u8(vshrn_n_u16(vreinterpretq_u16_u8(m), 4)), 0);
}

// 0xff in each lane equal to `a` or `b`.
static inline uint8x16_t fzf_eq2(const char *p, unsigned char a,
                                 unsigned char b) {
  uint8x16_t v = vld1q_u8((const uint8_t *)p);
  return vorrq_u8(vceqq_u8(v, vdupq_n_u8(a)), vceqq_u8(v, vdupq_n_u8(b)));
}

static inline uint8x16_t fzf_high_bits(const char *p) {
  return vcgeq_u8(vld1q_u8((const uint8_t *)p), vdupq_n_u8(0x80));
}

// 4 lanes of 4 bytes, set where p[i] == c.
static inline uint8x16_t fzf_eq_i32(const int32_t *p, int32_t c) {
  return vreinterpretq_u8_u32(vceqq_s32(vld1q_s32(p), vdupq_n_s32(c)));
}

// One fzf_gap_run() block. Sets h[k] = max(v - k, 0) and c[k] = 0 for 8 cells
// and returns 8 lanes of 2 bytes, set where t[k] == pc.
static inline uint8x16_t fzf_gap_block(const int32_t *t, int16_t *h, int16_t *c,
                                       int32_t pc, int16_t v) {
  static const int16_t iota[8] = {0, 1, 2, 3, 4, 5, 6, 7};
  vst1q_s16(
      h, vmaxq_s16(vsubq_s16(vdupq_n_s16(v), vld1q_s16(iota)), vdupq_n_s16(0)));
  vst1q_s16(c, vdupq_n_s16(0));
  uint32x4_t lo = vreinterpretq_u32_u8(fzf_eq_i32(t, pc));
  uint32x4_t hi = vreinterpretq_u32_u8(fzf_eq_i32(t + 4, pc));
  return vreinterpretq_u8_u16(vcombine_u16(vmovn_u32(lo), vmovn_u32(hi)));
}
#endif

#if defined(FZF_SIMD_SSE2) || defined(FZF_SIMD_NEON)
#define FZF_SIMD 1

#if defined(_MSC_VER) && !defined(__clang__)
#include <intrin.h>
static inline unsigned fzf_ctz64(uint64_t x) {
  unsigned long i;
  _BitScanForward64(&i, x);
  return (unsigned)i;
}
static inline unsigned fzf_clz64(uint64_t x) {
  unsigned long i;
  _BitScanReverse64(&i, x);
  return 63 - (unsigned)i;
}
#else
#define fzf_ctz64(x) ((unsigned)__builtin_ctzll(x))
#define fzf_clz64(x) ((unsigned)__builtin_clzll(x))
#endif

// Index of the first or last byte lane set in fzf_lanes() output, or -1.
static inline int fzf_first_lane(uint64_t x) {
  return x ? (int)(fzf_ctz64(x) / FZF_LANE_BITS) : -1;
}

static inline int fzf_last_lane(uint64_t x) {
  return x ? (int)((63 - fzf_clz64(x)) / FZF_LANE_BITS) : -1;
}

// `x` without its lanes below `n`, for n < 16.
static inline uint64_t fzf_lanes_from(uint64_t x, size_t n) {
  return x >> (n * FZF_LANE_BITS) << (n * FZF_LANE_BITS);
}
#endif

/* Index of the first byte in s[from, len) equal to `a` or `b`, or -1. */
static inline int32_t fzf_find2_scalar(const char *s, size_t len, size_t from,
                                       unsigned char a, unsigned char b) {
  for (size_t i = from; i < len; i++) {
    unsigned char c = (unsigned char)s[i];
    if (c == a || c == b) {
      return (int32_t)i;
    }
  }
  return -1;
}

/* The vector loads may start before `from`, so a short tail still gets one
 * load ending at `len`. */
static inline int32_t fzf_find2(const char *s, size_t len, size_t from,
                                unsigned char a, unsigned char b) {
#if defined(FZF_SIMD)
  if (len >= FZF_SIMD_W) {
    size_t i = from;
    for (; i + FZF_SIMD_W <= len; i += FZF_SIMD_W) {
      int lane = fzf_first_lane(fzf_lanes(fzf_eq2(s + i, a, b)));
      if (lane >= 0) {
        return (int32_t)(i + (size_t)lane);
      }
    }
    if (i < len) {
      size_t at = len - FZF_SIMD_W;
      int lane = fzf_first_lane(
          fzf_lanes_from(fzf_lanes(fzf_eq2(s + at, a, b)), i - at));
      if (lane >= 0) {
        return (int32_t)(at + (size_t)lane);
      }
    }
    return -1;
  }
#endif
  return fzf_find2_scalar(s, len, from, a, b);
}

/* Index of the last byte in s[from, len) equal to `a` or `b`, or -1. */
static inline int32_t fzf_rfind2_scalar(const char *s, size_t len, size_t from,
                                        unsigned char a, unsigned char b) {
  for (size_t i = len; i > from; i--) {
    unsigned char c = (unsigned char)s[i - 1];
    if (c == a || c == b) {
      return (int32_t)(i - 1);
    }
  }
  return -1;
}

static inline int32_t fzf_rfind2(const char *s, size_t len, size_t from,
                                 unsigned char a, unsigned char b) {
#if defined(FZF_SIMD)
  if (len >= FZF_SIMD_W) {
    // A load that overlaps the previous one needs no mask, because the shared
    // lanes had no match.
    for (size_t i = len; i > from;) {
      size_t at = i >= FZF_SIMD_W ? i - FZF_SIMD_W : 0;
      uint64_t x = fzf_lanes(fzf_eq2(s + at, a, b));
      int lane = fzf_last_lane(from > at ? fzf_lanes_from(x, from - at) : x);
      if (lane >= 0) {
        return (int32_t)(at + (size_t)lane);
      }
      i = at;
    }
    return -1;
  }
#endif
  return fzf_rfind2_scalar(s, len, from, a, b);
}

/* Index of the first element of p[0, n) equal to `c`, or n. */
static inline size_t fzf_find_i32_scalar(const int32_t *p, size_t n,
                                         int32_t c) {
  size_t i = 0;
  while (i < n && p[i] != c) {
    i++;
  }
  return i;
}

static inline size_t fzf_find_i32(const int32_t *p, size_t n, int32_t c) {
#if defined(FZF_SIMD)
  if (n >= 4) {
    size_t i = 0;
    for (; i + 4 <= n; i += 4) {
      int lane = fzf_first_lane(fzf_lanes(fzf_eq_i32(p + i, c)));
      if (lane >= 0) {
        return i + (size_t)lane / 4;
      }
    }
    int lane = fzf_first_lane(fzf_lanes(fzf_eq_i32(p + n - 4, c)));
    return lane >= 0 ? n - 4 + (size_t)lane / 4 : n;
  }
#endif
  return fzf_find_i32_scalar(p, n, c);
}

/* Fills one fuzzy_match_v2 DP row up to its next match. For each k before the
 * first t[k] == pc in [0, n), sets h[k] = max(first - k, 0) and c[k] = 0.
 * Returns that k, or n. */
static inline size_t fzf_gap_run_scalar(const int32_t *t, int16_t *h,
                                        int16_t *c, size_t n, int32_t pc,
                                        int32_t first) {
  size_t k = 0;
  for (; k < n && t[k] != pc; k++) {
    int32_t v = first - (int32_t)k;
    h[k] = v > 0 ? (int16_t)v : 0;
    c[k] = 0;
  }
  return k;
}

/* The vector path works in blocks of 8 cells. It may read t[] and write h[]
 * and c[] up to 7 entries past n, and writes the cells after the match too,
 * which the caller overwrites later. */
#define FZF_GAP_PAD 7

static inline size_t fzf_gap_run(const int32_t *t, int16_t *h, int16_t *c,
                                 size_t n, int32_t pc, int32_t first) {
#if defined(FZF_SIMD)
  for (size_t k = 0; k < n; k += 8) {
    // Clamped, so v - 7 fits in int16.
    int32_t v = first - (int32_t)k;
    int lane = fzf_first_lane(fzf_lanes(
        fzf_gap_block(t + k, h + k, c + k, pc, (int16_t)(v > -8 ? v : -8))));
    if (lane >= 0) {
      return min64u(k + (size_t)lane / 2, n);
    }
  }
  return n;
#else
  return fzf_gap_run_scalar(t, h, c, n, pc, first);
#endif
}

/* Index of the first byte in p[0, n) with the high bit set, or n. */
static inline size_t fzf_first_high_bit_scalar(const char *p, size_t n) {
  size_t i = 0;
  while (i < n && (unsigned char)p[i] < 0x80) {
    i++;
  }
  return i;
}

static inline size_t fzf_first_high_bit(const char *p, size_t n) {
#if defined(FZF_SIMD)
  if (n >= FZF_SIMD_W) {
    size_t i = 0;
    for (; i + FZF_SIMD_W <= n; i += FZF_SIMD_W) {
      int lane = fzf_first_lane(fzf_lanes(fzf_high_bits(p + i)));
      if (lane >= 0) {
        return i + (size_t)lane;
      }
    }
    // The last load overlaps bytes already searched, so it needs no mask.
    int lane = fzf_first_lane(fzf_lanes(fzf_high_bits(p + n - FZF_SIMD_W)));
    return lane >= 0 ? n - FZF_SIMD_W + (size_t)lane : n;
  }
#endif
  return fzf_first_high_bit_scalar(p, n);
}

/* For ASCII classes, CharNonWord is 0 and Lower < Upper < Number, so
 * bonus_for() reduces to this:
 *
 *   bonus = (cur == 0 || prev == 0) ? BonusBoundary
 *                                   : (cur > prev ? BonusCamel123 : 0)
 *
 * That only holds while BonusBoundary equals BonusNonWord. */
typedef char
    fzf_assert_boundary_eq_nonword[(BonusBoundary == BonusNonWord) ? 1 : -1];

/* Phase 1 of fuzzy_match_v2 for 16 ASCII bytes. Writes the case folded code
 * points to t[0, 16) and bonus_for(class[i-1], class[i]) to b[0, 16). `*prev`
 * is the class before src[0] on entry and of src[15] on exit. Returns the
 * number of characters done, which is 0 on targets without a vector path. */
static inline size_t fzf_phase1_chunk(const char *src, int32_t *t, int16_t *b,
                                      char_class *prev, bool case_sensitive) {
#if defined(FZF_SIMD_SSE2)
  const __m128i z = _mm_setzero_si128();
  __m128i v = _mm_loadu_si128((const __m128i *)(const void *)src);

  // SSE2 only has signed byte compares. Bytes from 0x80 up are negative, so
  // they fall outside every range.
  __m128i lower = _mm_and_si128(_mm_cmpgt_epi8(v, _mm_set1_epi8('a' - 1)),
                                _mm_cmpgt_epi8(_mm_set1_epi8('z' + 1), v));
  __m128i upper = _mm_and_si128(_mm_cmpgt_epi8(v, _mm_set1_epi8('A' - 1)),
                                _mm_cmpgt_epi8(_mm_set1_epi8('Z' + 1), v));
  __m128i digit = _mm_and_si128(_mm_cmpgt_epi8(v, _mm_set1_epi8('0' - 1)),
                                _mm_cmpgt_epi8(_mm_set1_epi8('9' + 1), v));
  __m128i cls = _mm_or_si128(
      _mm_or_si128(_mm_and_si128(lower, _mm_set1_epi8((char)CharLower)),
                   _mm_and_si128(upper, _mm_set1_epi8((char)CharUpper))),
      _mm_and_si128(digit, _mm_set1_epi8((char)CharNumber)));
  // Shift in the previous character's class.
  __m128i prev_cls =
      _mm_or_si128(_mm_slli_si128(cls, 1), _mm_cvtsi32_si128((int)*prev));

  __m128i boundary =
      _mm_or_si128(_mm_cmpeq_epi8(cls, z), _mm_cmpeq_epi8(prev_cls, z));
  __m128i camel = _mm_andnot_si128(boundary, _mm_cmpgt_epi8(cls, prev_cls));
  __m128i bonus =
      _mm_or_si128(_mm_and_si128(boundary, _mm_set1_epi8((char)BonusBoundary)),
                   _mm_and_si128(camel, _mm_set1_epi8((char)BonusCamel123)));
  __m128i folded =
      case_sensitive ? v
                     : _mm_add_epi8(v, _mm_and_si128(upper, _mm_set1_epi8(32)));

  __m128i lo = _mm_unpacklo_epi8(folded, z), hi = _mm_unpackhi_epi8(folded, z);
  _mm_storeu_si128((__m128i *)(void *)(t + 0), _mm_unpacklo_epi16(lo, z));
  _mm_storeu_si128((__m128i *)(void *)(t + 4), _mm_unpackhi_epi16(lo, z));
  _mm_storeu_si128((__m128i *)(void *)(t + 8), _mm_unpacklo_epi16(hi, z));
  _mm_storeu_si128((__m128i *)(void *)(t + 12), _mm_unpackhi_epi16(hi, z));
  _mm_storeu_si128((__m128i *)(void *)(b + 0), _mm_unpacklo_epi8(bonus, z));
  _mm_storeu_si128((__m128i *)(void *)(b + 8), _mm_unpackhi_epi8(bonus, z));

  // Byte 15 is the high half of word 7.
  *prev = (char_class)(((unsigned)_mm_extract_epi16(cls, 7)) >> 8);
  return FZF_SIMD_W;

#elif defined(FZF_SIMD_NEON)
  uint8x16_t v = vld1q_u8((const uint8_t *)src);
  uint8x16_t lower =
      vandq_u8(vcgeq_u8(v, vdupq_n_u8('a')), vcleq_u8(v, vdupq_n_u8('z')));
  uint8x16_t upper =
      vandq_u8(vcgeq_u8(v, vdupq_n_u8('A')), vcleq_u8(v, vdupq_n_u8('Z')));
  uint8x16_t digit =
      vandq_u8(vcgeq_u8(v, vdupq_n_u8('0')), vcleq_u8(v, vdupq_n_u8('9')));
  uint8x16_t cls =
      vorrq_u8(vorrq_u8(vandq_u8(lower, vdupq_n_u8((uint8_t)CharLower)),
                        vandq_u8(upper, vdupq_n_u8((uint8_t)CharUpper))),
               vandq_u8(digit, vdupq_n_u8((uint8_t)CharNumber)));
  // Shift in the previous character's class.
  uint8x16_t prev_cls = vextq_u8(vdupq_n_u8((uint8_t)*prev), cls, 15);

  const uint8x16_t z = vdupq_n_u8(0);
  uint8x16_t boundary = vorrq_u8(vceqq_u8(cls, z), vceqq_u8(prev_cls, z));
  uint8x16_t camel = vbicq_u8(vcgtq_u8(cls, prev_cls), boundary);
  uint8x16_t bonus =
      vorrq_u8(vandq_u8(boundary, vdupq_n_u8((uint8_t)BonusBoundary)),
               vandq_u8(camel, vdupq_n_u8((uint8_t)BonusCamel123)));
  uint8x16_t folded =
      case_sensitive ? v : vaddq_u8(v, vandq_u8(upper, vdupq_n_u8(32)));

  uint16x8_t lo = vmovl_u8(vget_low_u8(folded));
  uint16x8_t hi = vmovl_u8(vget_high_u8(folded));
  vst1q_s32(t + 0, vreinterpretq_s32_u32(vmovl_u16(vget_low_u16(lo))));
  vst1q_s32(t + 4, vreinterpretq_s32_u32(vmovl_u16(vget_high_u16(lo))));
  vst1q_s32(t + 8, vreinterpretq_s32_u32(vmovl_u16(vget_low_u16(hi))));
  vst1q_s32(t + 12, vreinterpretq_s32_u32(vmovl_u16(vget_high_u16(hi))));
  vst1q_s16(b + 0, vreinterpretq_s16_u16(vmovl_u8(vget_low_u8(bonus))));
  vst1q_s16(b + 8, vreinterpretq_s16_u16(vmovl_u8(vget_high_u8(bonus))));

  *prev = (char_class)vgetq_lane_u8(cls, 15);
  return FZF_SIMD_W;

#else
  (void)src, (void)t, (void)b, (void)prev, (void)case_sensitive;
  return 0;
#endif
}

#endif // FZF_SIMD_H_
