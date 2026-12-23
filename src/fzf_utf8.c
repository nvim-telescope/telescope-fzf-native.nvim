// UTF-8 decoding and the fzf_string_t constructors. The per character helpers
// are inline in fzf_utf8.h.

#include "fzf_utf8.h"

#include <string.h>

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
  size_t ulen = len;
  for (; i < len; i++) {
    if (s[i] >= 0x80) {
      size_t width;
      utf8_decode(s + i, len - i, &width);
      ulen -= width - 1;
      i += width - 1;
    }
  }
  return (fzf_string_t){.data = data, .len = len, .ulen = ulen, .ascii = false};
}

fzf_string_t fzf_make_string(const char *data, size_t len) {
  return make_string_inline(data, len);
}

fzf_string_t fzf_string_init(const char *data) {
  return make_string_inline(data, strlen(data));
}
