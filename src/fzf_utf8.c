// UTF-8 decoding and the fzf_string_t constructors. The per character helpers
// are inline in fzf_utf8.h.

#include "fzf_utf8.h"

#include <string.h>

/* Decode the code point starting at `s[0]`, with `len` bytes readable from `s`.
 * `*width` receives the number of bytes consumed, always at least one.
 *
 * Invalid lead bytes, truncated sequences, bad continuation bytes, overlong
 * encodings and surrogates decode as one byte with its raw value. Latin-1 and
 * binary input then match byte for byte, and no read goes past `s[len - 1]`. */
int32_t utf8_decode(const unsigned char *s, size_t len, size_t *width) {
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

/* Encode `cp` into `out`, which must have room for 4 bytes. Returns the number
 * of bytes written. */
size_t utf8_encode(int32_t cp, unsigned char *out) {
  if (cp < 0x80) {
    out[0] = (unsigned char)cp;
    return 1;
  }
  if (cp < 0x800) {
    out[0] = (unsigned char)(0xc0 | (cp >> 6));
    out[1] = (unsigned char)(0x80 | (cp & 0x3f));
    return 2;
  }
  if (cp < 0x10000) {
    out[0] = (unsigned char)(0xe0 | (cp >> 12));
    out[1] = (unsigned char)(0x80 | ((cp >> 6) & 0x3f));
    out[2] = (unsigned char)(0x80 | (cp & 0x3f));
    return 3;
  }
  out[0] = (unsigned char)(0xf0 | (cp >> 18));
  out[1] = (unsigned char)(0x80 | ((cp >> 12) & 0x3f));
  out[2] = (unsigned char)(0x80 | ((cp >> 6) & 0x3f));
  out[3] = (unsigned char)(0x80 | (cp & 0x3f));
  return 4;
}

/* Number of bytes the code point at byte offset `idx` occupies. */
size_t rune_width(const fzf_string_t *s, size_t idx) {
  size_t width;
  utf8_decode((const unsigned char *)s->data + idx, s->len - idx, &width);
  return width;
}

/* `i` is the offset of the first non ASCII byte. Code points are counted the
 * way the matcher decodes them, so `ulen` agrees with it on malformed bytes. */
fzf_string_t make_string_non_ascii(const char *data, size_t len, size_t i) {
  const unsigned char *s = (const unsigned char *)data;
  size_t ulen = i;
  while (i < len) {
    size_t width;
    utf8_decode(s + i, len - i, &width);
    i += width;
    ulen++;
  }
  return (fzf_string_t){.data = data, .len = len, .ulen = ulen, .ascii = false};
}

fzf_string_t fzf_make_string(const char *data, size_t len) {
  return make_string_inline(data, len);
}

fzf_string_t fzf_string_init(const char *data) {
  return make_string_inline(data, strlen(data));
}
