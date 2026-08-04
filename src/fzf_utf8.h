#ifndef FZF_UTF8_H_
#define FZF_UTF8_H_

#include "fzf.h"

#include <string.h>

int32_t utf8_decode(const unsigned char *s, size_t len, size_t *width);
size_t utf8_encode(int32_t cp, unsigned char *out);
size_t rune_width(const fzf_string_t *s, size_t idx);

/* Hot path helpers, kept inline. Each handles ASCII itself and only calls
 * into fzf_utf8.c for multi byte input. */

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
  if (!byte_offsets && src->ascii) {
    // Widen bytes, no decoding. This is once per candidate line, so it is worth
    // keeping as tight as the byte-only version it replaced.
    for (size_t i = 0; i < src->len; i++) {
      dest->data[i] = (unsigned char)src->data[i];
    }
    return;
  }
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
  size_t i = 0;
  while (i < len && (unsigned char)data[i] < 0x80) {
    i++;
  }
  if (i == len) {
    return (fzf_string_t){.data = data, .len = len, .ulen = len, .ascii = true};
  }
  return make_string_non_ascii(data, len, i);
}

#endif // FZF_UTF8_H_
