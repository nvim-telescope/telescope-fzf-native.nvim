#ifndef FZF_UTF8_H_
#define FZF_UTF8_H_

#include "fzf.h"
#include "fzf_simd.h"

#include <string.h>

/* Decode the code point starting at `s[0]`, with `len` bytes readable from `s`.
 * `*width` receives the number of bytes consumed, always at least one.
 *
 * Invalid lead bytes, truncated sequences, bad continuation bytes, overlong
 * encodings and surrogates decode as one byte with its raw value. Latin-1 and
 * binary input then match byte for byte, and no read goes past `s[len - 1]`. */
static inline int32_t utf8_decode(const unsigned char *s, size_t len,
                                  size_t *width) {
  unsigned char b0 = s[0];
  *width = 1;
  if (b0 < 0x80) {
    return b0;
  }
  if (b0 >= 0xc2 && b0 <= 0xdf) {
    if (len < 2 || (s[1] & 0xc0) != 0x80) {
      return b0;
    }
    *width = 2;
    return (int32_t)((b0 & 0x1fu) << 6) | (s[1] & 0x3f);
  }
  if (b0 >= 0xe0 && b0 <= 0xef) {
    if (len < 3 || (s[1] & 0xc0) != 0x80 || (s[2] & 0xc0) != 0x80) {
      return b0;
    }
    int32_t cp =
        (int32_t)((b0 & 0x0fu) << 12) | ((s[1] & 0x3f) << 6) | (s[2] & 0x3f);
    if (cp < 0x800 || (cp >= 0xd800 && cp <= 0xdfff)) {
      return b0; // overlong, or a surrogate half
    }
    *width = 3;
    return cp;
  }
  if (b0 >= 0xf0 && b0 <= 0xf4) {
    if (len < 4 || (s[1] & 0xc0) != 0x80 || (s[2] & 0xc0) != 0x80 ||
        (s[3] & 0xc0) != 0x80) {
      return b0;
    }
    int32_t cp = (int32_t)((b0 & 0x07u) << 18) | ((s[1] & 0x3f) << 12) |
                 ((s[2] & 0x3f) << 6) | (s[3] & 0x3f);
    if (cp < 0x10000 || cp > 0x10ffff) {
      return b0;
    }
    *width = 4;
    return cp;
  }
  return b0; // 0x80..0xc1 (continuation or overlong lead), 0xf5..0xff
}

size_t utf8_encode(int32_t cp, unsigned char *out);
size_t rune_width(const fzf_string_t *s, size_t idx);

/* Hot path helpers, kept inline. Each handles ASCII before decoding. */

/* Decode the code point at byte offset `*idx` and advance `*idx` past it. */
static inline int32_t next_rune(const fzf_string_t *s, size_t *idx) {
  unsigned char b = (unsigned char)s->data[*idx];
  if (b < 0x80) {
    (*idx)++;
    return b;
  }
  size_t width;
  int32_t cp =
      utf8_decode((const unsigned char *)s->data + *idx, s->len - *idx, &width);
  *idx += width;
  return cp;
}

/* Decode the code point at byte offset `idx` without advancing. */
static inline int32_t rune_at(const fzf_string_t *s, size_t idx) {
  unsigned char b = (unsigned char)s->data[idx];
  if (b < 0x80) {
    return b;
  }
  size_t width;
  return utf8_decode((const unsigned char *)s->data + idx, s->len - idx,
                     &width);
}

/* Byte offset of the code point that ends at `idx`. `idx` must be greater than
 * zero and sit on a code point boundary. */
static inline size_t prev_rune_start(const fzf_string_t *s, size_t idx) {
  // `idx` is a boundary, so a non continuation byte just before it can only be
  // a character one byte wide. Covers all of ASCII without decoding.
  if (((unsigned char)s->data[idx - 1] & 0xc0) != 0x80) {
    return idx - 1;
  }
  size_t limit = idx >= 4 ? idx - 4 : 0; // a code point is at most 4 bytes
  size_t start = idx - 1;
  while (start > limit && ((unsigned char)s->data[start] & 0xc0) == 0x80) {
    start--;
  }
  // If the lead byte does not reach `idx`, the bytes are malformed and each one
  // decodes as its own character.
  return start + rune_width(s, start) == idx ? start : idx - 1;
}

/* Decode `src` into an array of code points. A non NULL `byte_offsets` gets
 * `src->ulen + 1` entries, the byte offset of each code point followed by
 * `src->len`. */
static inline void decode_into(fzf_string_t *src, fzf_i32_t *dest,
                               fzf_i32_t *byte_offsets) {
  size_t idx = 0, i = 0;
  while (idx < src->len) {
    if (byte_offsets) {
      byte_offsets->data[i] = (int32_t)idx;
    }
    dest->data[i] = next_rune(src, &idx);
    i++;
  }
  if (byte_offsets) {
    byte_offsets->data[i] = (int32_t)src->len;
  }
}

fzf_string_t make_string_non_ascii(const char *data, size_t len, size_t i);

/* Inline because fzf_get_score() calls it for every candidate line. */
static inline fzf_string_t make_string_inline(const char *data, size_t len) {
  size_t i = fzf_first_high_bit(data, len);
  if (i == len) {
    return (fzf_string_t){.data = data, .len = len, .ulen = len, .ascii = true};
  }
  return make_string_non_ascii(data, len, i);
}

#endif // FZF_UTF8_H_
