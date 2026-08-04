#include "fzf.h"

#include <string.h>
#include <stdlib.h>

#define UNICODE_MAXASCII 0x7f

#define SFREE(x)                                                               \
  if (x) {                                                                     \
    free(x);                                                                   \
  }

/* Helpers */
#define free_alloc(obj)                                                        \
  if ((obj).allocated) {                                                       \
    free((obj).data);                                                          \
  }

#define gen_simple_slice(name, type)                                           \
  typedef struct {                                                             \
    type *data;                                                                \
    size_t size;                                                               \
  } name##_slice_t;                                                            \
  static name##_slice_t slice_##name(type *input, size_t from, size_t to) {    \
    return (name##_slice_t){.data = input + from, .size = to - from};          \
  }

#define gen_slice(name, type)                                                  \
  gen_simple_slice(name, type);                                                \
  static name##_slice_t slice_##name##_right(type *input, size_t to) {         \
    return slice_##name(input, 0, to);                                         \
  }

gen_slice(i16, int16_t);
gen_simple_slice(i32, int32_t);
gen_slice(str, const char);
#undef gen_slice
#undef gen_simple_slice

typedef int32_t char_class;

typedef enum {
  ScoreMatch = 16,
  ScoreGapStart = -3,
  ScoreGapExtention = -1,
  BonusBoundary = ScoreMatch / 2,
  BonusNonWord = ScoreMatch / 2,
  BonusCamel123 = BonusBoundary + ScoreGapExtention,
  BonusConsecutive = -(ScoreGapStart + ScoreGapExtention),
  BonusFirstCharMultiplier = 2,
} score_t;

typedef enum {
  CharNonWord = 0,
  CharLower,
  CharUpper,
  CharLetter,
  CharNumber
} char_types;

/* UTF-8 ------------------------------------------------------------------ */

/* Decode the code point starting at `s[0]`, with `len` bytes readable from `s`.
 * `*width` receives the number of bytes consumed, always at least one.
 *
 * Malformed input is never fatal. An invalid lead byte, a truncated sequence, a
 * bad continuation byte, an overlong encoding and a surrogate all decode as a
 * single byte whose raw value is returned. That keeps latin-1 and outright
 * binary input matching byte for byte the way it did before UTF-8 support, and
 * it guarantees we never read past `s[len - 1]`.
 */
static int32_t utf8_decode(const unsigned char *s, size_t len, size_t *width) {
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
static size_t utf8_encode(int32_t cp, unsigned char *out) {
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

/* Decode the code point at byte offset `*idx` and advance `*idx` past it.
 *
 * The single byte case is spelled out here rather than left to utf8_decode so
 * that ASCII input -- almost all input -- costs a compare and an increment.
 * This runs once per character per candidate line per keystroke. */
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

/* Number of bytes the code point at byte offset `idx` occupies. */
static size_t rune_width(const fzf_string_t *s, size_t idx) {
  size_t width;
  utf8_decode((const unsigned char *)s->data + idx, s->len - idx, &width);
  return width;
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
  // If the candidate lead byte does not actually span up to `idx` the bytes are
  // malformed, and utf8_decode treated each of them as its own character.
  return start + rune_width(s, start) == idx ? start : idx - 1;
}

fzf_string_t fzf_make_string(const char *data, size_t len) {
  const unsigned char *s = (const unsigned char *)data;
  size_t i = 0;
  while (i < len && s[i] < 0x80) {
    i++;
  }
  if (i == len) {
    // Pure ASCII, the overwhelmingly common case: one tight scan, no decoding.
    return (fzf_string_t){.data = data, .len = len, .ulen = len, .ascii = true};
  }
  // Count code points exactly the way the matcher will decode them, so `ulen`
  // and the decode loops can never disagree -- including on malformed bytes,
  // where counting non continuation bytes would give a different answer.
  size_t ulen = i;
  while (i < len) {
    size_t width;
    utf8_decode(s + i, len - i, &width);
    i += width;
    ulen++;
  }
  return (fzf_string_t){.data = data, .len = len, .ulen = ulen, .ascii = false};
}

/* This runs for every candidate line on every keystroke, so the ASCII case gets
 * a single pass: scan to the first non ASCII byte or the NUL, and if that was
 * the NUL we are done without ever calling strlen. */
fzf_string_t fzf_string_init(const char *data) {
  const unsigned char *s = (const unsigned char *)data;
  size_t i = 0;
  while (s[i] != '\0' && s[i] < 0x80) {
    i++;
  }
  if (s[i] == '\0') {
    return (fzf_string_t){.data = data, .len = i, .ulen = i, .ascii = true};
  }
  return fzf_make_string(data, i + strlen(data + i));
}

/* Unicode case folding and normalization ---------------------------------- */

static int32_t utf8_tolower_table(int32_t cp) {
  if (((0x0041 <= cp) && (0x005a >= cp)) ||
      ((0x00c0 <= cp) && (0x00d6 >= cp)) ||
      ((0x00d8 <= cp) && (0x00de >= cp)) ||
      ((0x0391 <= cp) && (0x03a1 >= cp)) ||
      ((0x03a3 <= cp) && (0x03ab >= cp)) ||
      ((0x0410 <= cp) && (0x042f >= cp))) {
    cp += 32;
  } else if ((0x0400 <= cp) && (0x040f >= cp)) {
    cp += 80;
  } else if (((0x0100 <= cp) && (0x012f >= cp)) ||
             ((0x0132 <= cp) && (0x0137 >= cp)) ||
             ((0x014a <= cp) && (0x0177 >= cp)) ||
             ((0x0182 <= cp) && (0x0185 >= cp)) ||
             ((0x01a0 <= cp) && (0x01a5 >= cp)) ||
             ((0x01de <= cp) && (0x01ef >= cp)) ||
             ((0x01f8 <= cp) && (0x021f >= cp)) ||
             ((0x0222 <= cp) && (0x0233 >= cp)) ||
             ((0x0246 <= cp) && (0x024f >= cp)) ||
             ((0x03d8 <= cp) && (0x03ef >= cp)) ||
             ((0x0460 <= cp) && (0x0481 >= cp)) ||
             ((0x048a <= cp) && (0x04ff >= cp))) {
    cp |= 0x1;
  } else if (((0x0139 <= cp) && (0x0148 >= cp)) ||
             ((0x0179 <= cp) && (0x017e >= cp)) ||
             ((0x01af <= cp) && (0x01b0 >= cp)) ||
             ((0x01b3 <= cp) && (0x01b6 >= cp)) ||
             ((0x01cd <= cp) && (0x01dc >= cp))) {
    cp += 1;
    cp &= ~0x1;
  } else {
    switch (cp) {
    case 0x0178: return 0x00ff;
    case 0x0243: return 0x0180;
    case 0x018e: return 0x01dd;
    case 0x023d: return 0x019a;
    case 0x0220: return 0x019e;
    case 0x01b7: return 0x0292;
    case 0x01c4: return 0x01c6;
    case 0x01c7: return 0x01c9;
    case 0x01ca: return 0x01cc;
    case 0x01f1: return 0x01f3;
    case 0x01f7: return 0x01bf;
    case 0x0187: return 0x0188;
    case 0x018b: return 0x018c;
    case 0x0191: return 0x0192;
    case 0x0198: return 0x0199;
    case 0x01a7: return 0x01a8;
    case 0x01ac: return 0x01ad;
    case 0x01af: return 0x01b0;
    case 0x01b8: return 0x01b9;
    case 0x01bc: return 0x01bd;
    case 0x01f4: return 0x01f5;
    case 0x023b: return 0x023c;
    case 0x0241: return 0x0242;
    case 0x03fd: return 0x037b;
    case 0x03fe: return 0x037c;
    case 0x03ff: return 0x037d;
    case 0x037f: return 0x03f3;
    case 0x0386: return 0x03ac;
    case 0x0388: return 0x03ad;
    case 0x0389: return 0x03ae;
    case 0x038a: return 0x03af;
    case 0x038c: return 0x03cc;
    case 0x038e: return 0x03cd;
    case 0x038f: return 0x03ce;
    case 0x0370: return 0x0371;
    case 0x0372: return 0x0373;
    case 0x0376: return 0x0377;
    case 0x03f4: return 0x03b8;
    case 0x03cf: return 0x03d7;
    case 0x03f9: return 0x03f2;
    case 0x03f7: return 0x03f8;
    case 0x03fa: return 0x03fb;
    default: break;
    }
  }

  return cp;
}

static int32_t utf8_toupper_table(int32_t cp) {
  if (((0x0061 <= cp) && (0x007a >= cp)) ||
      ((0x00e0 <= cp) && (0x00f6 >= cp)) ||
      ((0x00f8 <= cp) && (0x00fe >= cp)) ||
      ((0x03b1 <= cp) && (0x03c1 >= cp)) ||
      ((0x03c3 <= cp) && (0x03cb >= cp)) ||
      ((0x0430 <= cp) && (0x044f >= cp))) {
    cp -= 32;
  } else if ((0x0450 <= cp) && (0x045f >= cp)) {
    cp -= 80;
  } else if (((0x0100 <= cp) && (0x012f >= cp)) ||
             ((0x0132 <= cp) && (0x0137 >= cp)) ||
             ((0x014a <= cp) && (0x0177 >= cp)) ||
             ((0x0182 <= cp) && (0x0185 >= cp)) ||
             ((0x01a0 <= cp) && (0x01a5 >= cp)) ||
             ((0x01de <= cp) && (0x01ef >= cp)) ||
             ((0x01f8 <= cp) && (0x021f >= cp)) ||
             ((0x0222 <= cp) && (0x0233 >= cp)) ||
             ((0x0246 <= cp) && (0x024f >= cp)) ||
             ((0x03d8 <= cp) && (0x03ef >= cp)) ||
             ((0x0460 <= cp) && (0x0481 >= cp)) ||
             ((0x048a <= cp) && (0x04ff >= cp))) {
    cp &= ~0x1;
  } else if (((0x0139 <= cp) && (0x0148 >= cp)) ||
             ((0x0179 <= cp) && (0x017e >= cp)) ||
             ((0x01af <= cp) && (0x01b0 >= cp)) ||
             ((0x01b3 <= cp) && (0x01b6 >= cp)) ||
             ((0x01cd <= cp) && (0x01dc >= cp))) {
    cp -= 1;
    cp |= 0x1;
  } else {
    switch (cp) {
    default: break;
    case 0x00ff: return 0x0178;
    case 0x0180: return 0x0243;
    case 0x01dd: return 0x018e;
    case 0x019a: return 0x023d;
    case 0x019e: return 0x0220;
    case 0x0292: return 0x01b7;
    case 0x01c6: return 0x01c4;
    case 0x01c9: return 0x01c7;
    case 0x01cc: return 0x01ca;
    case 0x01f3: return 0x01f1;
    case 0x01bf: return 0x01f7;
    case 0x0188: return 0x0187;
    case 0x018c: return 0x018b;
    case 0x0192: return 0x0191;
    case 0x0199: return 0x0198;
    case 0x01a8: return 0x01a7;
    case 0x01ad: return 0x01ac;
    case 0x01b0: return 0x01af;
    case 0x01b9: return 0x01b8;
    case 0x01bd: return 0x01bc;
    case 0x01f5: return 0x01f4;
    case 0x023c: return 0x023b;
    case 0x0242: return 0x0241;
    case 0x037b: return 0x03fd;
    case 0x037c: return 0x03fe;
    case 0x037d: return 0x03ff;
    case 0x03f3: return 0x037f;
    case 0x03ac: return 0x0386;
    case 0x03ad: return 0x0388;
    case 0x03ae: return 0x0389;
    case 0x03af: return 0x038a;
    case 0x03cc: return 0x038c;
    case 0x03cd: return 0x038e;
    case 0x03ce: return 0x038f;
    case 0x0371: return 0x0370;
    case 0x0373: return 0x0372;
    case 0x0377: return 0x0376;
    case 0x03d1: return 0x0398;
    case 0x03d7: return 0x03cf;
    case 0x03f2: return 0x03f9;
    case 0x03f8: return 0x03f7;
    case 0x03fb: return 0x03fa;
    }
  }

  return cp;
}

/* fzf's normalization table: strip diacritics so "danco" matches "Danço". */
static int32_t normalize_rune_table(int32_t cp) {
  switch (cp) {
  case 0x00E1: return 'a';
  case 0x0103: return 'a';
  case 0x01CE: return 'a';
  case 0x00E2: return 'a';
  case 0x00E4: return 'a';
  case 0x0227: return 'a';
  case 0x1EA1: return 'a';
  case 0x0201: return 'a';
  case 0x00E0: return 'a';
  case 0x1EA3: return 'a';
  case 0x0203: return 'a';
  case 0x0101: return 'a';
  case 0x0105: return 'a';
  case 0x1E9A: return 'a';
  case 0x00E5: return 'a';
  case 0x1E01: return 'a';
  case 0x00E3: return 'a';
  case 0x0363: return 'a';
  case 0x0250: return 'a';
  case 0x1E03: return 'b';
  case 0x1E05: return 'b';
  case 0x0253: return 'b';
  case 0x1E07: return 'b';
  case 0x0180: return 'b';
  case 0x0183: return 'b';
  case 0x0107: return 'c';
  case 0x010D: return 'c';
  case 0x00E7: return 'c';
  case 0x0109: return 'c';
  case 0x0255: return 'c';
  case 0x010B: return 'c';
  case 0x0188: return 'c';
  case 0x023C: return 'c';
  case 0x0368: return 'c';
  case 0x0297: return 'c';
  case 0x2184: return 'c';
  case 0x010F: return 'd';
  case 0x1E11: return 'd';
  case 0x1E13: return 'd';
  case 0x0221: return 'd';
  case 0x1E0B: return 'd';
  case 0x1E0D: return 'd';
  case 0x0257: return 'd';
  case 0x1E0F: return 'd';
  case 0x0111: return 'd';
  case 0x0256: return 'd';
  case 0x018C: return 'd';
  case 0x0369: return 'd';
  case 0x00E9: return 'e';
  case 0x0115: return 'e';
  case 0x011B: return 'e';
  case 0x0229: return 'e';
  case 0x1E19: return 'e';
  case 0x00EA: return 'e';
  case 0x00EB: return 'e';
  case 0x0117: return 'e';
  case 0x1EB9: return 'e';
  case 0x0205: return 'e';
  case 0x00E8: return 'e';
  case 0x1EBB: return 'e';
  case 0x025D: return 'e';
  case 0x0207: return 'e';
  case 0x0113: return 'e';
  case 0x0119: return 'e';
  case 0x0247: return 'e';
  case 0x1E1B: return 'e';
  case 0x1EBD: return 'e';
  case 0x0364: return 'e';
  case 0x029A: return 'e';
  case 0x025E: return 'e';
  case 0x025B: return 'e';
  case 0x0258: return 'e';
  case 0x025C: return 'e';
  case 0x01DD: return 'e';
  case 0x1D08: return 'e';
  case 0x1E1F: return 'f';
  case 0x0192: return 'f';
  case 0x01F5: return 'g';
  case 0x011F: return 'g';
  case 0x01E7: return 'g';
  case 0x0123: return 'g';
  case 0x011D: return 'g';
  case 0x0121: return 'g';
  case 0x0260: return 'g';
  case 0x1E21: return 'g';
  case 0x01E5: return 'g';
  case 0x0261: return 'g';
  case 0x1E2B: return 'h';
  case 0x021F: return 'h';
  case 0x1E29: return 'h';
  case 0x0125: return 'h';
  case 0x1E27: return 'h';
  case 0x1E23: return 'h';
  case 0x1E25: return 'h';
  case 0x02AE: return 'h';
  case 0x0266: return 'h';
  case 0x1E96: return 'h';
  case 0x0127: return 'h';
  case 0x036A: return 'h';
  case 0x0265: return 'h';
  case 0x2095: return 'h';
  case 0x00ED: return 'i';
  case 0x012D: return 'i';
  case 0x01D0: return 'i';
  case 0x00EE: return 'i';
  case 0x00EF: return 'i';
  case 0x1ECB: return 'i';
  case 0x0209: return 'i';
  case 0x00EC: return 'i';
  case 0x1EC9: return 'i';
  case 0x020B: return 'i';
  case 0x012B: return 'i';
  case 0x012F: return 'i';
  case 0x0268: return 'i';
  case 0x1E2D: return 'i';
  case 0x0129: return 'i';
  case 0x0365: return 'i';
  case 0x0131: return 'i';
  case 0x1D09: return 'i';
  case 0x1D62: return 'i';
  case 0x2071: return 'i';
  case 0x01F0: return 'j';
  case 0x0135: return 'j';
  case 0x029D: return 'j';
  case 0x0249: return 'j';
  case 0x025F: return 'j';
  case 0x0237: return 'j';
  case 0x1E31: return 'k';
  case 0x01E9: return 'k';
  case 0x0137: return 'k';
  case 0x1E33: return 'k';
  case 0x0199: return 'k';
  case 0x1E35: return 'k';
  case 0x029E: return 'k';
  case 0x2096: return 'k';
  case 0x013A: return 'l';
  case 0x019A: return 'l';
  case 0x026C: return 'l';
  case 0x013E: return 'l';
  case 0x013C: return 'l';
  case 0x1E3D: return 'l';
  case 0x0234: return 'l';
  case 0x1E37: return 'l';
  case 0x1E3B: return 'l';
  case 0x0140: return 'l';
  case 0x026B: return 'l';
  case 0x026D: return 'l';
  case 0x0142: return 'l';
  case 0x2097: return 'l';
  case 0x1E3F: return 'm';
  case 0x1E41: return 'm';
  case 0x1E43: return 'm';
  case 0x0271: return 'm';
  case 0x0270: return 'm';
  case 0x036B: return 'm';
  case 0x1D1F: return 'm';
  case 0x026F: return 'm';
  case 0x2098: return 'm';
  case 0x0144: return 'n';
  case 0x0148: return 'n';
  case 0x0146: return 'n';
  case 0x1E4B: return 'n';
  case 0x0235: return 'n';
  case 0x1E45: return 'n';
  case 0x1E47: return 'n';
  case 0x01F9: return 'n';
  case 0x0272: return 'n';
  case 0x1E49: return 'n';
  case 0x019E: return 'n';
  case 0x0273: return 'n';
  case 0x00F1: return 'n';
  case 0x2099: return 'n';
  case 0x00F3: return 'o';
  case 0x014F: return 'o';
  case 0x01D2: return 'o';
  case 0x00F4: return 'o';
  case 0x00F6: return 'o';
  case 0x022F: return 'o';
  case 0x1ECD: return 'o';
  case 0x0151: return 'o';
  case 0x020D: return 'o';
  case 0x00F2: return 'o';
  case 0x1ECF: return 'o';
  case 0x01A1: return 'o';
  case 0x020F: return 'o';
  case 0x014D: return 'o';
  case 0x01EB: return 'o';
  case 0x00F8: return 'o';
  case 0x1D13: return 'o';
  case 0x00F5: return 'o';
  case 0x0366: return 'o';
  case 0x0275: return 'o';
  case 0x1D17: return 'o';
  case 0x0254: return 'o';
  case 0x1D11: return 'o';
  case 0x1D12: return 'o';
  case 0x1D16: return 'o';
  case 0x1E55: return 'p';
  case 0x1E57: return 'p';
  case 0x01A5: return 'p';
  case 0x209A: return 'p';
  case 0x024B: return 'q';
  case 0x02A0: return 'q';
  case 0x0155: return 'r';
  case 0x0159: return 'r';
  case 0x0157: return 'r';
  case 0x1E59: return 'r';
  case 0x1E5B: return 'r';
  case 0x0211: return 'r';
  case 0x027E: return 'r';
  case 0x027F: return 'r';
  case 0x027B: return 'r';
  case 0x0213: return 'r';
  case 0x1E5F: return 'r';
  case 0x027C: return 'r';
  case 0x027A: return 'r';
  case 0x024D: return 'r';
  case 0x027D: return 'r';
  case 0x036C: return 'r';
  case 0x0279: return 'r';
  case 0x1D63: return 'r';
  case 0x015B: return 's';
  case 0x0161: return 's';
  case 0x015F: return 's';
  case 0x015D: return 's';
  case 0x0219: return 's';
  case 0x1E61: return 's';
  case 0x1E9B: return 's';
  case 0x1E63: return 's';
  case 0x0282: return 's';
  case 0x023F: return 's';
  case 0x017F: return 's';
  case 0x00DF: return 's';
  case 0x209B: return 's';
  case 0x0165: return 't';
  case 0x0163: return 't';
  case 0x1E71: return 't';
  case 0x021B: return 't';
  case 0x0236: return 't';
  case 0x1E97: return 't';
  case 0x1E6B: return 't';
  case 0x1E6D: return 't';
  case 0x01AD: return 't';
  case 0x1E6F: return 't';
  case 0x01AB: return 't';
  case 0x0288: return 't';
  case 0x0167: return 't';
  case 0x036D: return 't';
  case 0x0287: return 't';
  case 0x209C: return 't';
  case 0x0289: return 'u';
  case 0x00FA: return 'u';
  case 0x016D: return 'u';
  case 0x01D4: return 'u';
  case 0x1E77: return 'u';
  case 0x00FB: return 'u';
  case 0x1E73: return 'u';
  case 0x00FC: return 'u';
  case 0x1EE5: return 'u';
  case 0x0171: return 'u';
  case 0x0215: return 'u';
  case 0x00F9: return 'u';
  case 0x1EE7: return 'u';
  case 0x01B0: return 'u';
  case 0x0217: return 'u';
  case 0x016B: return 'u';
  case 0x0173: return 'u';
  case 0x016F: return 'u';
  case 0x1E75: return 'u';
  case 0x0169: return 'u';
  case 0x0367: return 'u';
  case 0x1D1D: return 'u';
  case 0x1D1E: return 'u';
  case 0x1D64: return 'u';
  case 0x1E7F: return 'v';
  case 0x028B: return 'v';
  case 0x1E7D: return 'v';
  case 0x036E: return 'v';
  case 0x028C: return 'v';
  case 0x1D65: return 'v';
  case 0x1E83: return 'w';
  case 0x0175: return 'w';
  case 0x1E85: return 'w';
  case 0x1E87: return 'w';
  case 0x1E89: return 'w';
  case 0x1E81: return 'w';
  case 0x1E98: return 'w';
  case 0x028D: return 'w';
  case 0x1E8D: return 'x';
  case 0x1E8B: return 'x';
  case 0x036F: return 'x';
  case 0x00FD: return 'y';
  case 0x0177: return 'y';
  case 0x00FF: return 'y';
  case 0x1E8F: return 'y';
  case 0x1EF5: return 'y';
  case 0x1EF3: return 'y';
  case 0x1EF7: return 'y';
  case 0x01B4: return 'y';
  case 0x0233: return 'y';
  case 0x1E99: return 'y';
  case 0x024F: return 'y';
  case 0x1EF9: return 'y';
  case 0x028E: return 'y';
  case 0x017A: return 'z';
  case 0x017E: return 'z';
  case 0x1E91: return 'z';
  case 0x0291: return 'z';
  case 0x017C: return 'z';
  case 0x1E93: return 'z';
  case 0x0225: return 'z';
  case 0x1E95: return 'z';
  case 0x0290: return 'z';
  case 0x01B6: return 'z';
  case 0x0240: return 'z';
  case 0x0251: return 'a';
  case 0x00C1: return 'A';
  case 0x00C2: return 'A';
  case 0x00C4: return 'A';
  case 0x00C0: return 'A';
  case 0x00C5: return 'A';
  case 0x023A: return 'A';
  case 0x00C3: return 'A';
  case 0x1D00: return 'A';
  case 0x0181: return 'B';
  case 0x0243: return 'B';
  case 0x0299: return 'B';
  case 0x1D03: return 'B';
  case 0x00C7: return 'C';
  case 0x023B: return 'C';
  case 0x1D04: return 'C';
  case 0x018A: return 'D';
  case 0x0189: return 'D';
  case 0x1D05: return 'D';
  case 0x00C9: return 'E';
  case 0x00CA: return 'E';
  case 0x00CB: return 'E';
  case 0x00C8: return 'E';
  case 0x0246: return 'E';
  case 0x0190: return 'E';
  case 0x018E: return 'E';
  case 0x1D07: return 'E';
  case 0x0193: return 'G';
  case 0x029B: return 'G';
  case 0x0262: return 'G';
  case 0x029C: return 'H';
  case 0x00CD: return 'I';
  case 0x00CE: return 'I';
  case 0x00CF: return 'I';
  case 0x0130: return 'I';
  case 0x00CC: return 'I';
  case 0x0197: return 'I';
  case 0x026A: return 'I';
  case 0x0248: return 'J';
  case 0x1D0A: return 'J';
  case 0x1D0B: return 'K';
  case 0x023D: return 'L';
  case 0x1D0C: return 'L';
  case 0x029F: return 'L';
  case 0x019C: return 'M';
  case 0x1D0D: return 'M';
  case 0x019D: return 'N';
  case 0x0220: return 'N';
  case 0x00D1: return 'N';
  case 0x0274: return 'N';
  case 0x1D0E: return 'N';
  case 0x00D3: return 'O';
  case 0x00D4: return 'O';
  case 0x00D6: return 'O';
  case 0x00D2: return 'O';
  case 0x019F: return 'O';
  case 0x00D8: return 'O';
  case 0x00D5: return 'O';
  case 0x0186: return 'O';
  case 0x1D0F: return 'O';
  case 0x1D10: return 'O';
  case 0x1D18: return 'P';
  case 0x024A: return 'Q';
  case 0x024C: return 'R';
  case 0x0280: return 'R';
  case 0x0281: return 'R';
  case 0x1D19: return 'R';
  case 0x1D1A: return 'R';
  case 0x023E: return 'T';
  case 0x01AE: return 'T';
  case 0x1D1B: return 'T';
  case 0x0244: return 'U';
  case 0x00DA: return 'U';
  case 0x00DB: return 'U';
  case 0x00DC: return 'U';
  case 0x00D9: return 'U';
  case 0x1D1C: return 'U';
  case 0x01B2: return 'V';
  case 0x0245: return 'V';
  case 0x1D20: return 'V';
  case 0x1D21: return 'W';
  case 0x00DD: return 'Y';
  case 0x0178: return 'Y';
  case 0x024E: return 'Y';
  case 0x028F: return 'Y';
  case 0x1D22: return 'Z';
  case 0x1EAE: return 'A';
  case 0x1EA4: return 'A';
  case 0x1EB0: return 'A';
  case 0x1EA6: return 'A';
  case 0x1EB2: return 'A';
  case 0x1EA8: return 'A';
  case 0x1EB4: return 'A';
  case 0x1EAA: return 'A';
  case 0x1EB6: return 'A';
  case 0x1EAC: return 'A';
  case 0x1EAF: return 'a';
  case 0x1EA5: return 'a';
  case 0x1EB1: return 'a';
  case 0x1EA7: return 'a';
  case 0x1EB3: return 'a';
  case 0x1EA9: return 'a';
  case 0x1EB5: return 'a';
  case 0x1EAB: return 'a';
  case 0x1EB7: return 'a';
  case 0x1EAD: return 'a';
  case 0x1EBE: return 'E';
  case 0x1EC0: return 'E';
  case 0x1EC2: return 'E';
  case 0x1EC4: return 'E';
  case 0x1EC6: return 'E';
  case 0x1EBF: return 'e';
  case 0x1EC1: return 'e';
  case 0x1EC3: return 'e';
  case 0x1EC5: return 'e';
  case 0x1EC7: return 'e';
  case 0x1ED0: return 'O';
  case 0x1EDA: return 'O';
  case 0x1ED2: return 'O';
  case 0x1EDC: return 'O';
  case 0x1ED4: return 'O';
  case 0x1EDE: return 'O';
  case 0x1ED6: return 'O';
  case 0x1EE0: return 'O';
  case 0x1ED8: return 'O';
  case 0x1EE2: return 'O';
  case 0x1ED1: return 'o';
  case 0x1EDB: return 'o';
  case 0x1ED3: return 'o';
  case 0x1EDD: return 'o';
  case 0x1ED5: return 'o';
  case 0x1EDF: return 'o';
  case 0x1ED7: return 'o';
  case 0x1EE1: return 'o';
  case 0x1ED9: return 'o';
  case 0x1EE3: return 'o';
  case 0x1EE8: return 'U';
  case 0x1EEA: return 'U';
  case 0x1EEC: return 'U';
  case 0x1EEE: return 'U';
  case 0x1EF0: return 'U';
  case 0x1EE9: return 'u';
  case 0x1EEB: return 'u';
  case 0x1EED: return 'u';
  case 0x1EEF: return 'u';
  case 0x1EF1: return 'u';
  }
  return cp;
}

/* The table bodies above are far too large for the compiler to inline, and
 * these are called once per character per candidate line. Keep the ASCII case
 * -- which is nearly all of it -- a compare and an add, and only pay for a call
 * when the input is actually non ASCII. */
static inline int32_t utf8_tolower(int32_t cp) {
  if (cp < 0x80) {
    return (cp >= 'A' && cp <= 'Z') ? cp + 32 : cp;
  }
  return utf8_tolower_table(cp);
}

static inline int32_t utf8_toupper(int32_t cp) {
  if (cp < 0x80) {
    return (cp >= 'a' && cp <= 'z') ? cp - 32 : cp;
  }
  return utf8_toupper_table(cp);
}

static bool utf8_islower(int32_t cp) {
  return cp != utf8_toupper(cp);
}

static bool utf8_isupper(int32_t cp) {
  return cp != utf8_tolower(cp);
}

static inline int32_t normalize_rune(int32_t cp) {
  if (cp < 0x00c0 || cp > 0x2184) {
    return cp;
  }
  return normalize_rune_table(cp);
}

/* Fold a text code point the way the pattern was folded. Normalizing first
 * also lowercases code points like U+0130 (İ -> I) that utf8_tolower has no
 * mapping for. */
static inline int32_t fold_rune(int32_t c, bool case_sensitive,
                                bool normalize) {
  if (normalize) {
    c = normalize_rune(c);
  }
  if (!case_sensitive) {
    c = utf8_tolower(c);
  }
  return c;
}

/* fold_rune() for a code point of known class. Only CharUpper needs the
 * lowercase lookup, unless normalizing turned it into an ASCII capital. */
static inline int32_t fold_classified_rune(int32_t c, char_class class,
                                           bool case_sensitive,
                                           bool normalize) {
  if (normalize) {
    int32_t n = normalize_rune(c);
    if (n != c) {
      return case_sensitive ? n : utf8_tolower(n);
    }
  }
  return !case_sensitive && class == CharUpper ? utf8_tolower(c) : c;
}

/* Approximation of unicode.IsNumber for the decimal blocks that actually turn
 * up in file names. */
static bool rune_is_number(int32_t cp) {
  return (cp >= 0x0660 && cp <= 0x0669) || // Arabic-Indic
         (cp >= 0x06f0 && cp <= 0x06f9) || // extended Arabic-Indic
         (cp >= 0x0966 && cp <= 0x096f) || // Devanagari
         (cp >= 0x0e50 && cp <= 0x0e59) || // Thai
         (cp >= 0xff10 && cp <= 0xff19);   // fullwidth
}

/* Approximation of (IsPunct || IsSymbol || IsMark || IsControl) for cp >= 0x80.
 * Deliberately allow-by-default: anything not listed here counts as a letter,
 * so caseless scripts get CharLetter rather than CharNonWord. Classifying them
 * as non-word would hand out a word boundary bonus at every single character
 * and wreck the scores for e.g. CJK paths. */
static bool rune_is_non_word(int32_t cp) {
  if (cp <= 0x00bf) {
    return true; // C1 controls plus latin-1 punctuation and symbols
  }
  if (cp == 0x00d7 || cp == 0x00f7) {
    return true; // multiplication and division signs
  }
  if (cp >= 0x02b0 && cp <= 0x036f) {
    return true; // spacing modifiers and combining marks
  }
  if (cp >= 0x2000 && cp <= 0x2bff) {
    return true; // punctuation, currency, letterlike, arrows, math, symbols
  }
  if (cp >= 0x3000 && cp <= 0x303f) {
    return true; // CJK symbols and punctuation
  }
  if (cp >= 0xfe30 && cp <= 0xfe6f) {
    return true; // CJK compatibility and small form variants
  }
  if (cp >= 0xff01 && cp <= 0xff20) {
    return true; // fullwidth ASCII punctuation
  }
  if (cp >= 0x1f000) {
    return true; // emoji and other supplementary symbols
  }
  return false;
}

static int32_t index_byte(fzf_string_t *string, char b) {
  for (size_t i = 0; i < string->len; i++) {
    if (string->data[i] == b) {
      return (int32_t)i;
    }
  }
  return -1;
}

// ASCII only, unlike isspace() whose answer for bytes >= 0x80 depends on the
// locale and could split a UTF-8 sequence. fzf trims Unicode whitespace too.
static inline bool is_space(uint8_t c) {
  return c == ' ' || (c >= '\t' && c <= '\r');
}

static size_t leading_whitespaces(fzf_string_t *str) {
  size_t whitespaces = 0;
  while (whitespaces < str->len && is_space((uint8_t)str->data[whitespaces])) {
    whitespaces++;
  }
  return whitespaces;
}

static size_t trailing_whitespaces(fzf_string_t *str) {
  size_t whitespaces = 0;
  while (whitespaces < str->len &&
         is_space((uint8_t)str->data[str->len - 1 - whitespaces])) {
    whitespaces++;
  }
  return whitespaces;
}

/* Decode `src` into an array of code points. When `byte_offsets` is non NULL it
 * is filled with `src->ulen + 1` entries mapping each code point index to its
 * byte offset, with a trailing entry holding `src->len`; that is what turns the
 * v2 backtrace's code point indices back into the byte offsets callers want. */
static void decode_into(fzf_string_t *src, fzf_i32_t *dest,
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

static void copy_into_i16(i16_slice_t *src, fzf_i16_t *dest) {
  for (size_t i = 0; i < src->size; i++) {
    dest->data[i] = src->data[i];
  }
}

// char* helpers
static char *trim_whitespace_left(char *str, size_t *len) {
  for (size_t i = 0; i < *len; i++) {
    if (str[0] == ' ') {
      (*len)--;
      str++;
    } else {
      break;
    }
  }
  return str;
}

static bool has_prefix(const char *str, const char *prefix, size_t prefix_len) {
  return strncmp(prefix, str, prefix_len) == 0;
}

static bool has_suffix(const char *str, size_t len, const char *suffix,
                       size_t suffix_len) {
  return len >= suffix_len &&
         strncmp(slice_str(str, len - suffix_len, len).data, suffix,
                 suffix_len) == 0;
}

static char *str_replace_char(char *str, char find, char replace) {
  char *current_pos = strchr(str, find);
  while (current_pos) {
    *current_pos = replace;
    current_pos = strchr(current_pos, find);
  }
  return str;
}

static char *str_replace(char *orig, char *rep, char *with) {
  if (!orig || !rep || !with) {
    return NULL;
  }

  char *result;
  char *ins;
  char *tmp;

  size_t len_rep = strlen(rep);
  size_t len_front = 0;
  size_t len_orig = strlen(orig);
  size_t len_with = strlen(with);
  size_t count = 0;

  if (len_rep == 0) {
    return NULL;
  }

  ins = orig;
  for (; (tmp = strstr(ins, rep)); ++count) {
    ins = tmp + len_rep;
  }

  tmp = result = (char *)malloc(len_orig + (len_with - len_rep) * count + 1);
  if (!result) {
    return NULL;
  }

  while (count--) {
    ins = strstr(orig, rep);
    len_front = (size_t)(ins - orig);
    tmp = strncpy(tmp, orig, len_front) + len_front;
    tmp = strcpy(tmp, with) + len_with;
    orig += len_front + len_rep;
    len_orig -= len_front + len_rep;
  }
  strncpy(tmp, orig, len_orig);
  tmp[len_orig] = 0;
  return result;
}

/* UTF-8 aware lowercase. Returns a fresh NUL terminated buffer and writes the
 * new byte length to `*out_len`. The output never exceeds `size` bytes,
 * because a code point whose lowercase form needs more bytes is copied as is.
 */
static char *str_tolower(const char *str, size_t size, size_t *out_len) {
  unsigned char *lower_str = (unsigned char *)malloc(size + 1);
  const unsigned char *s = (const unsigned char *)str;
  size_t i = 0, o = 0;
  while (i < size) {
    size_t width;
    int32_t cp = utf8_decode(s + i, size - i, &width);
    int32_t lower = utf8_tolower(cp);
    unsigned char buf[4];
    size_t owidth = (lower == cp) ? 0 : utf8_encode(lower, buf);
    if (owidth == 0 || owidth > width) {
      memcpy(lower_str + o, s + i, width);
      o += width;
    } else {
      memcpy(lower_str + o, buf, owidth);
      o += owidth;
    }
    i += width;
  }
  lower_str[o] = '\0';
  *out_len = o;
  return (char *)lower_str;
}

static bool is_normalized(const char *text, size_t len) {
  const unsigned char *d = (const unsigned char *)text;
  size_t i = 0;
  while (i < len) {
    size_t width;
    int32_t cp = utf8_decode(d + i, len - i, &width);
    if (normalize_rune(cp) != cp) {
      return false;
    }
    i += width;
  }
  return true;
}

static int16_t max16(int16_t a, int16_t b) {
  return (a > b) ? a : b;
}

static size_t min64u(size_t a, size_t b) {
  return (a < b) ? a : b;
}

fzf_position_t *fzf_pos_array(size_t len) {
  fzf_position_t *pos = (fzf_position_t *)malloc(sizeof(fzf_position_t));
  pos->size = 0;
  pos->cap = len;
  if (len > 0) {
    pos->data = (uint32_t *)malloc(len * sizeof(uint32_t));
  } else {
    pos->data = NULL;
  }
  return pos;
}

static void resize_pos(fzf_position_t *pos, size_t add_len, size_t comp) {
  if (!pos || pos->size + comp <= pos->cap) {
    return;
  }
  // Grow geometrically. A multi byte match appends one position per byte, so
  // the linear `cap += add_len` this replaced turned the v2 backtrace into a
  // realloc per code point.
  size_t want = pos->size + comp;
  size_t grown = pos->cap ? pos->cap * 2 : (add_len > 0 ? add_len : 1);
  pos->cap = grown > want ? grown : want;
  pos->data = (uint32_t *)realloc(pos->data, sizeof(uint32_t) * pos->cap);
}

static void unsafe_append_pos(fzf_position_t *pos, size_t value) {
  resize_pos(pos, pos->cap, 1);
  pos->data[pos->size] = value;
  pos->size++;
}

static void append_pos(fzf_position_t *pos, size_t value) {
  if (pos) {
    unsafe_append_pos(pos, value);
  }
}

static void insert_range(fzf_position_t *pos, size_t start, size_t end) {
  if (!pos || end <= start) {
    return;
  }

  resize_pos(pos, end - start, end - start);
  for (size_t k = start; k < end; k++) {
    pos->data[pos->size] = k;
    pos->size++;
  }
}

static fzf_i16_t alloc16(size_t *offset, fzf_slab_t *slab, size_t size) {
  if (slab != NULL && slab->I16.cap > *offset + size) {
    i16_slice_t slice = slice_i16(slab->I16.data, *offset, (*offset) + size);
    *offset = *offset + size;
    return (fzf_i16_t){.data = slice.data,
                       .size = slice.size,
                       .cap = slice.size,
                       .allocated = false};
  }
  int16_t *data = (int16_t *)malloc(size * sizeof(int16_t));
  memset(data, 0, size * sizeof(int16_t));
  return (fzf_i16_t){
      .data = data, .size = size, .cap = size, .allocated = true};
}

static fzf_i32_t alloc32(size_t *offset, fzf_slab_t *slab, size_t size) {
  if (slab != NULL && slab->I32.cap > *offset + size) {
    i32_slice_t slice = slice_i32(slab->I32.data, *offset, (*offset) + size);
    *offset = *offset + size;
    return (fzf_i32_t){.data = slice.data,
                       .size = slice.size,
                       .cap = slice.size,
                       .allocated = false};
  }
  int32_t *data = (int32_t *)malloc(size * sizeof(int32_t));
  memset(data, 0, size * sizeof(int32_t));
  return (fzf_i32_t){
      .data = data, .size = size, .cap = size, .allocated = true};
}

static inline char_class char_class_of_ascii(int32_t cp) {
  if (cp >= 'a' && cp <= 'z') {
    return CharLower;
  }
  if (cp >= 'A' && cp <= 'Z') {
    return CharUpper;
  }
  if (cp >= '0' && cp <= '9') {
    return CharNumber;
  }
  return CharNonWord;
}

/* Stand-in for Go's unicode.IsLower/IsUpper/IsNumber/IsLetter, which we have no
 * Unicode database for. Case is exact wherever the utf8_tolower/utf8_toupper
 * tables reach (Latin, Latin Extended-A/B, Greek, Cyrillic); numbers cover the
 * common decimal blocks; everything left over that is not obviously punctuation
 * counts as a letter. So caseless scripts (CJK, Hebrew, Arabic, Thai) land on
 * CharLetter, which is what fzf does and what keeps their scores sane. */
static char_class char_class_of_non_ascii(int32_t cp) {
  if (utf8_islower(cp)) {
    return CharLower;
  }
  if (utf8_isupper(cp)) {
    return CharUpper;
  }
  if (rune_is_number(cp)) {
    return CharNumber;
  }
  if (rune_is_non_word(cp)) {
    return CharNonWord;
  }
  return CharLetter;
}

static inline char_class char_class_of(int32_t cp) {
  if (cp <= UNICODE_MAXASCII) {
    return char_class_of_ascii(cp);
  }
  return char_class_of_non_ascii(cp);
}

static inline int16_t bonus_for(char_class prev_class, char_class class) {
  if (prev_class == CharNonWord && class != CharNonWord) {
    return BonusBoundary;
  }
  if ((prev_class == CharLower && class == CharUpper) ||
      (prev_class != CharNumber && class == CharNumber)) {
    return BonusCamel123;
  }
  if (class == CharNonWord) {
    return BonusNonWord;
  }
  return 0;
}

// `idx` is a byte offset and must sit on a code point boundary.
static int16_t bonus_at(fzf_string_t *input, size_t idx) {
  if (idx == 0) {
    return BonusBoundary;
  }
  return bonus_for(char_class_of(rune_at(input, prev_rune_start(input, idx))),
                   char_class_of(rune_at(input, idx)));
}

static int32_t try_skip(fzf_string_t *input, bool case_sensitive, char b,
                        int32_t from) {
  str_slice_t slice = slice_str(input->data, (size_t)from, input->len);
  fzf_string_t byte_array = {
      .data = slice.data, .len = slice.size, .ulen = slice.size, .ascii = true};
  int32_t idx = index_byte(&byte_array, b);
  if (idx == 0) {
    return from;
  }

  if (!case_sensitive && b >= 'a' && b <= 'z') {
    if (idx > 0) {
      str_slice_t tmp = slice_str_right(byte_array.data, (size_t)idx);
      byte_array.data = tmp.data;
      byte_array.len = tmp.size;
      byte_array.ulen = tmp.size;
    }
    int32_t uidx = index_byte(&byte_array, (char)(b - 32));
    if (uidx >= 0) {
      idx = uidx;
    }
  }
  if (idx < 0) {
    return -1;
  }

  return from + idx;
}

/* Cheap byte level prefilter. Returns a lower bound on where a match can start,
 * or -1 when there cannot be one. Mirrors fzf's asciiFuzzyIndex:
 *
 *   - non ASCII text: we cannot byte scan it, so give up on the optimisation
 *     and report 0 rather than claiming anything,
 *   - ASCII text with a non ASCII pattern: a match is impossible.
 *
 * The returned index is a code point index. That is only meaningful because it
 * is either 0, or the text is ASCII and code point index == byte offset. */
static int32_t ascii_fuzzy_index(fzf_string_t *input, fzf_string_t *pattern,
                                 bool case_sensitive) {
  if (!input->ascii) {
    return 0;
  }
  if (!pattern->ascii) {
    return -1;
  }

  int32_t first_idx = 0;
  int32_t idx = 0;
  for (size_t pidx = 0; pidx < pattern->len; pidx++) {
    idx = try_skip(input, case_sensitive, pattern->data[pidx], idx);
    if (idx < 0) {
      return -1;
    }
    if (pidx == 0 && idx > 0) {
      first_idx = idx - 1;
    }
    idx++;
  }

  return first_idx;
}

// `sidx` and `eidx` are byte offsets on code point boundaries.
static int32_t calculate_score(bool case_sensitive, bool normalize,
                               fzf_string_t *text, fzf_string_t *pattern,
                               size_t sidx, size_t eidx, fzf_position_t *pos) {
  const size_t M = pattern->ulen;

  size_t pidx = 0;
  int32_t score = 0;
  int32_t consecutive = 0;
  bool in_gap = false;
  int16_t first_bonus = 0;

  resize_pos(pos, M, M);
  int32_t prev_class = CharNonWord;
  if (sidx > 0) {
    prev_class = char_class_of(rune_at(text, prev_rune_start(text, sidx)));
  }
  size_t idx = sidx;
  while (idx < eidx) {
    size_t cstart = idx;
    int32_t c = next_rune(text, &idx);
    int32_t class = char_class_of(c);
    c = fold_rune(c, case_sensitive, normalize);
    // Once the whole pattern has been consumed nothing can match any more; the
    // remaining characters only contribute gap penalties.
    size_t pnext = pidx;
    int32_t p = pidx < pattern->len ? next_rune(pattern, &pnext) : -1;
    if (c == p) {
      // Report every byte of the code point, so a highlight covers the whole
      // glyph instead of splitting it.
      for (size_t b = cstart; b < idx; b++) {
        append_pos(pos, b);
      }
      score += ScoreMatch;
      int16_t bonus = bonus_for(prev_class, class);
      if (consecutive == 0) {
        first_bonus = bonus;
      } else {
        if (bonus == BonusBoundary) {
          first_bonus = bonus;
        }
        bonus = max16(max16(bonus, first_bonus), BonusConsecutive);
      }
      if (pidx == 0) {
        score += (int32_t)(bonus * BonusFirstCharMultiplier);
      } else {
        score += (int32_t)bonus;
      }
      in_gap = false;
      consecutive++;
      pidx = pnext;
    } else {
      if (in_gap) {
        score += ScoreGapExtention;
      } else {
        score += ScoreGapStart;
      }
      in_gap = true;
      consecutive = 0;
      first_bonus = 0;
    }
    prev_class = class;
  }
  return score;
}

fzf_result_t fzf_fuzzy_match_v1(bool case_sensitive, bool normalize,
                                fzf_string_t *text, fzf_string_t *pattern,
                                fzf_position_t *pos, fzf_slab_t *slab) {
  if (pattern->len == 0) {
    return (fzf_result_t){0, 0, 0};
  }
  if (ascii_fuzzy_index(text, pattern, case_sensitive) < 0) {
    return (fzf_result_t){-1, -1, 0};
  }

  // Forward scan: find the earliest end of a match. All offsets are bytes.
  size_t ppos = 0;
  int32_t sidx = -1;
  int32_t eidx = -1;
  size_t idx = 0;
  while (idx < text->len) {
    size_t cstart = idx;
    int32_t c = next_rune(text, &idx);
    c = fold_rune(c, case_sensitive, normalize);
    size_t pnext = ppos;
    if (c == next_rune(pattern, &pnext)) {
      if (sidx < 0) {
        sidx = (int32_t)cstart;
      }
      ppos = pnext;
      if (ppos == pattern->len) {
        eidx = (int32_t)idx;
        break;
      }
    }
  }
  if (sidx >= 0 && eidx >= 0) {
    size_t start = (size_t)sidx;
    size_t end = (size_t)eidx;
    // Backward scan: tighten the start. `idx >= start` on a size_t was always
    // true once idx wrapped past 0, so this used to read out of bounds whenever
    // the break was not reached.
    ppos = pattern->len;
    size_t back = end;
    while (back > start) {
      size_t cstart = prev_rune_start(text, back);
      int32_t c = rune_at(text, cstart);
      c = fold_rune(c, case_sensitive, normalize);
      size_t pprev = prev_rune_start(pattern, ppos);
      if (c == rune_at(pattern, pprev)) {
        ppos = pprev;
        if (ppos == 0) {
          start = cstart;
          break;
        }
      }
      back = cstart;
    }

    int32_t score = calculate_score(case_sensitive, normalize, text, pattern,
                                    start, end, pos);
    return (fzf_result_t){(int32_t)start, (int32_t)end, score};
  }
  return (fzf_result_t){-1, -1, 0};
}

fzf_result_t fzf_fuzzy_match_v2(bool case_sensitive, bool normalize,
                                fzf_string_t *text, fzf_string_t *pattern,
                                fzf_position_t *pos, fzf_slab_t *slab) {
  // Everything in here is indexed by code point, not by byte. `rb` maps those
  // indices back to byte offsets on the way out.
  const size_t M = pattern->ulen;
  const size_t N = text->ulen;
  if (M == 0) {
    return (fzf_result_t){0, 0, 0};
  }
  if (slab != NULL && N * M > slab->I16.cap) {
    return fzf_fuzzy_match_v1(case_sensitive, normalize, text, pattern, pos,
                              slab);
  }

  size_t idx;
  {
    int32_t tmp_idx = ascii_fuzzy_index(text, pattern, case_sensitive);
    if (tmp_idx < 0) {
      return (fzf_result_t){-1, -1, 0};
    }
    idx = (size_t)tmp_idx;
  }

  size_t offset16 = 0;
  size_t offset32 = 0;

  fzf_i16_t h0 = alloc16(&offset16, slab, N);
  fzf_i16_t c0 = alloc16(&offset16, slab, N);
  // Bonus point for each positions
  fzf_i16_t bo = alloc16(&offset16, slab, N);
  // The first occurrence of each character in the pattern
  fzf_i32_t f = alloc32(&offset32, slab, M);
  // Rune array
  fzf_i32_t t = alloc32(&offset32, slab, N);
  // Code point index -> byte offset. Only needed when the two differ, so ASCII
  // input -- the overwhelmingly common case -- allocates nothing extra.
  bool needs_map = text->len != text->ulen;
  fzf_i32_t rb = needs_map ? alloc32(&offset32, slab, N + 1)
                           : (fzf_i32_t){NULL, 0, 0, false};
  decode_into(text, &t, needs_map ? &rb : NULL);
  // Pattern code points, so the DP can compare code point to code point. An
  // ASCII pattern needs no array at all: each byte already is its code point,
  // and skipping the allocation matters because this runs per candidate line.
  bool decode_pat = !pattern->ascii;
  fzf_i32_t p =
      decode_pat ? alloc32(&offset32, slab, M) : (fzf_i32_t){NULL, 0, 0, false};
  if (decode_pat) {
    decode_into(pattern, &p, NULL);
  }

#define RUNE_TO_BYTE(i) (needs_map ? (size_t)rb.data[i] : (size_t)(i))
#define PAT_RUNE(i)                                                            \
  (decode_pat ? p.data[i] : (int32_t)(unsigned char)pattern->data[i])

  // Phase 2. Calculate bonus for each point
  int16_t max_score = 0;
  size_t max_score_pos = 0;

  size_t pidx = 0;
  size_t last_idx = 0;

  int32_t pchar0 = PAT_RUNE(0);
  int32_t pchar = pchar0;
  int16_t prev_h0 = 0;
  int32_t prev_class = CharNonWord;
  bool in_gap = false;

  i32_slice_t t_sub = slice_i32(t.data, idx, t.size); // T[idx:];
  i16_slice_t h0_sub =
      slice_i16_right(slice_i16(h0.data, idx, h0.size).data, t_sub.size);
  i16_slice_t c0_sub =
      slice_i16_right(slice_i16(c0.data, idx, c0.size).data, t_sub.size);
  i16_slice_t b_sub =
      slice_i16_right(slice_i16(bo.data, idx, bo.size).data, t_sub.size);

  for (size_t off = 0; off < t_sub.size; off++) {
    char_class class;
    int32_t c = t_sub.data[off];
    class = char_class_of(c);
    c = fold_classified_rune(c, class, case_sensitive, normalize);

    t_sub.data[off] = c;
    int16_t bonus = bonus_for(prev_class, class);
    b_sub.data[off] = bonus;
    prev_class = class;
    if (c == pchar) {
      if (pidx < M) {
        f.data[pidx] = (int32_t)(idx + off);
        pidx++;
        pchar = PAT_RUNE(min64u(pidx, M - 1));
      }
      last_idx = idx + off;
    }

    if (c == pchar0) {
      int16_t score = ScoreMatch + bonus * BonusFirstCharMultiplier;
      h0_sub.data[off] = score;
      c0_sub.data[off] = 1;
      if (M == 1 && (score > max_score)) {
        max_score = score;
        max_score_pos = idx + off;
        if (bonus == BonusBoundary) {
          break;
        }
      }
      in_gap = false;
    } else {
      if (in_gap) {
        h0_sub.data[off] = max16(prev_h0 + ScoreGapExtention, 0);
      } else {
        h0_sub.data[off] = max16(prev_h0 + ScoreGapStart, 0);
      }
      c0_sub.data[off] = 0;
      in_gap = true;
    }
    prev_h0 = h0_sub.data[off];
  }
#define FREE_PHASE2                                                            \
  if (decode_pat) {                                                            \
    free_alloc(p);                                                             \
  }                                                                            \
  if (needs_map) {                                                             \
    free_alloc(rb);                                                            \
  }                                                                            \
  free_alloc(t);                                                               \
  free_alloc(f);                                                               \
  free_alloc(bo);                                                              \
  free_alloc(c0);                                                              \
  free_alloc(h0)

  if (pidx != M) {
    FREE_PHASE2;
    return (fzf_result_t){-1, -1, 0};
  }
  if (M == 1) {
    size_t start = RUNE_TO_BYTE(max_score_pos);
    size_t end = RUNE_TO_BYTE(max_score_pos + 1);
    FREE_PHASE2;
    insert_range(pos, start, end);
    return (fzf_result_t){(int32_t)start, (int32_t)end, max_score};
  }

  size_t f0 = (size_t)f.data[0];
  size_t width = last_idx - f0 + 1;
  fzf_i16_t h = alloc16(&offset16, slab, width * M);
  {
    i16_slice_t h0_tmp_slice = slice_i16(h0.data, f0, last_idx + 1);
    copy_into_i16(&h0_tmp_slice, &h);
  }

  fzf_i16_t c = alloc16(&offset16, slab, width * M);
  {
    i16_slice_t c0_tmp_slice = slice_i16(c0.data, f0, last_idx + 1);
    copy_into_i16(&c0_tmp_slice, &c);
  }

  i32_slice_t f_sub = slice_i32(f.data, 1, f.size);
  for (size_t off = 0; off < f_sub.size; off++) {
    size_t foff = (size_t)f_sub.data[off];
    pchar = PAT_RUNE(off + 1);
    pidx = off + 1;
    size_t row = pidx * width;
    in_gap = false;
    t_sub = slice_i32(t.data, foff, last_idx + 1);
    b_sub = slice_i16_right(slice_i16(bo.data, foff, bo.size).data, t_sub.size);
    i16_slice_t c_sub = slice_i16_right(
        slice_i16(c.data, row + foff - f0, c.size).data, t_sub.size);
    i16_slice_t c_diag = slice_i16_right(
        slice_i16(c.data, row + foff - f0 - 1 - width, c.size).data,
        t_sub.size);
    i16_slice_t h_sub = slice_i16_right(
        slice_i16(h.data, row + foff - f0, h.size).data, t_sub.size);
    i16_slice_t h_diag = slice_i16_right(
        slice_i16(h.data, row + foff - f0 - 1 - width, h.size).data,
        t_sub.size);
    i16_slice_t h_left = slice_i16_right(
        slice_i16(h.data, row + foff - f0 - 1, h.size).data, t_sub.size);
    h_left.data[0] = 0;
    for (size_t j = 0; j < t_sub.size; j++) {
      int32_t ch = t_sub.data[j];
      size_t col = j + foff;
      int16_t s1 = 0;
      int16_t s2 = 0;
      int16_t consecutive = 0;

      if (in_gap) {
        s2 = h_left.data[j] + ScoreGapExtention;
      } else {
        s2 = h_left.data[j] + ScoreGapStart;
      }

      if (pchar == ch) {
        s1 = h_diag.data[j] + ScoreMatch;
        int16_t b = b_sub.data[j];
        consecutive = c_diag.data[j] + 1;
        if (b == BonusBoundary) {
          consecutive = 1;
        } else if (consecutive > 1) {
          b = max16(b, max16(BonusConsecutive,
                             bo.data[col - ((size_t)consecutive) + 1]));
        }
        if (s1 + b < s2) {
          s1 += b_sub.data[j];
          consecutive = 0;
        } else {
          s1 += b;
        }
      }
      c_sub.data[j] = consecutive;
      in_gap = s1 < s2;
      int16_t score = max16(max16(s1, s2), 0);
      if (pidx == M - 1 && (score > max_score)) {
        max_score = score;
        max_score_pos = col;
      }
      h_sub.data[j] = score;
    }
  }

  resize_pos(pos, M, M);
  size_t j = f0;
  {
    // The backtrace walks the DP table from the best cell back to the start of
    // the match. It runs even when `pos` is NULL, because `j` is where the
    // match begins and therefore the result's start offset -- returning
    // max_score_pos there (as this used to when positions were not requested)
    // reported the end of the match as its start.
    size_t i = M - 1;
    size_t jj = max_score_pos;
    bool prefer_match = true;
    for (;;) {
      size_t row = i;
      size_t ii = row * width;
      size_t j0 = jj - f0;
      int16_t s = h.data[ii + j0];

      int16_t s1 = 0;
      int16_t s2 = 0;
      if (i > 0 && jj >= (size_t)f.data[i]) {
        s1 = h.data[ii - width + j0 - 1];
      }
      if (jj > (size_t)f.data[i]) {
        s2 = h.data[ii + j0 - 1];
      }

      if (s > s1 && (s > s2 || (s == s2 && prefer_match))) {
        // One code point matched: report every byte of it so a highlight
        // covers the whole glyph.
        if (needs_map) {
          insert_range(pos, RUNE_TO_BYTE(jj), RUNE_TO_BYTE(jj + 1));
        } else {
          // append_pos, not unsafe_append_pos: this loop also runs for
          // fzf_get_score, which passes pos == NULL.
          append_pos(pos, jj);
        }
        if (i == 0) {
          j = jj;
          break;
        }
        i--;
      }
      // The row below was only filled from column f[row + 1] on.
      prefer_match = c.data[ii + j0] > 1 ||
                     (row + 1 < M && jj + 1 >= (size_t)f.data[row + 1] &&
                      c.data[ii + width + j0 + 1] > 0);
      if (jj == f0) {
        // Defensive: without this `jj--` wraps and indexes h far out of bounds
        // if the append condition never fires all the way down.
        j = jj;
        break;
      }
      jj--;
    }
  }

  size_t start_byte = RUNE_TO_BYTE(j);
  size_t end_byte = RUNE_TO_BYTE(max_score_pos + 1);

  free_alloc(h);
  free_alloc(c);
  FREE_PHASE2;
  return (fzf_result_t){(int32_t)start_byte, (int32_t)end_byte,
                        (int32_t)max_score};
#undef FREE_PHASE2
#undef RUNE_TO_BYTE
}

fzf_result_t fzf_exact_match_naive(bool case_sensitive, bool normalize,
                                   fzf_string_t *text, fzf_string_t *pattern,
                                   fzf_position_t *pos, fzf_slab_t *slab) {
  if (pattern->len == 0) {
    return (fzf_result_t){0, 0, 0};
  }
  if (text->ulen < pattern->ulen) {
    return (fzf_result_t){-1, -1, 0};
  }
  if (ascii_fuzzy_index(text, pattern, case_sensitive) < 0) {
    return (fzf_result_t){-1, -1, 0};
  }

  // All offsets are bytes. `cand` remembers where the candidate match started,
  // which is what makes restarting possible: the original `idx -= pidx` rewound
  // by a count of pattern *characters*, which is meaningless once characters
  // are not all one byte wide.
  size_t idx = 0, pidx = 0, cand = 0;
  size_t best_start = 0, best_end = 0;
  int16_t bonus = 0, best_bonus = -1;
  while (idx < text->len) {
    size_t cstart = idx;
    int32_t c = next_rune(text, &idx);
    c = fold_rune(c, case_sensitive, normalize);
    size_t pnext = pidx;
    if (c == next_rune(pattern, &pnext)) {
      if (pidx == 0) {
        cand = cstart;
        bonus = bonus_at(text, cstart);
      }
      pidx = pnext;
      if (pidx == pattern->len) {
        if (bonus > best_bonus) {
          best_start = cand;
          best_end = idx;
          best_bonus = bonus;
        }
        if (bonus == BonusBoundary) {
          break;
        }
        // Retry from one character past where this candidate began.
        idx = cand;
        next_rune(text, &idx);
        pidx = 0;
        bonus = 0;
      }
    } else if (pidx > 0) {
      idx = cand;
      next_rune(text, &idx);
      pidx = 0;
      bonus = 0;
    }
  }
  if (best_bonus >= 0) {
    int32_t score = calculate_score(case_sensitive, normalize, text, pattern,
                                    best_start, best_end, NULL);
    insert_range(pos, best_start, best_end);
    return (fzf_result_t){(int32_t)best_start, (int32_t)best_end, score};
  }
  return (fzf_result_t){-1, -1, 0};
}

fzf_result_t fzf_prefix_match(bool case_sensitive, bool normalize,
                              fzf_string_t *text, fzf_string_t *pattern,
                              fzf_position_t *pos, fzf_slab_t *slab) {
  if (pattern->len == 0) {
    return (fzf_result_t){0, 0, 0};
  }
  size_t trimmed_len = 0;
  /* TODO(conni2461): i feel this is wrong */
  if (!is_space((uint8_t)pattern->data[0])) {
    trimmed_len = leading_whitespaces(text);
  }
  // Whitespace is ASCII only, so the byte count is also the code point count.
  if (text->ulen - trimmed_len < pattern->ulen) {
    return (fzf_result_t){-1, -1, 0};
  }
  size_t idx = trimmed_len, pidx = 0;
  while (pidx < pattern->len) {
    int32_t c = next_rune(text, &idx);
    c = fold_rune(c, case_sensitive, normalize);
    if (c != next_rune(pattern, &pidx)) {
      return (fzf_result_t){-1, -1, 0};
    }
  }
  size_t start = trimmed_len;
  // The byte cursor, not `start + pattern->len`: the text and the pattern can
  // encode the same characters with different widths once normalization or
  // case folding is in play.
  size_t end = idx;
  int32_t score = calculate_score(case_sensitive, normalize, text, pattern,
                                  start, end, NULL);
  insert_range(pos, start, end);
  return (fzf_result_t){(int32_t)start, (int32_t)end, score};
}

fzf_result_t fzf_suffix_match(bool case_sensitive, bool normalize,
                              fzf_string_t *text, fzf_string_t *pattern,
                              fzf_position_t *pos, fzf_slab_t *slab) {
  size_t trimmed_len = text->len;
  size_t trimmed_ulen = text->ulen;
  const size_t M = pattern->len;
  /* TODO(conni2461): i think this is wrong */
  if (M == 0 || !is_space((uint8_t)pattern->data[M - 1])) {
    // Whitespace is ASCII only, so one count serves for both units.
    size_t ws = trailing_whitespaces(text);
    trimmed_len -= ws;
    trimmed_ulen -= ws;
  }
  if (M == 0) {
    return (fzf_result_t){(int32_t)trimmed_len, (int32_t)trimmed_len, 0};
  }
  // `size_t diff = trimmed_len - M; if (diff < 0)` never fired -- size_t is
  // unsigned -- so a pattern longer than the text read text->data[SIZE_MAX].
  if (trimmed_ulen < pattern->ulen) {
    return (fzf_result_t){-1, -1, 0};
  }
  // Walk back over the last pattern->ulen code points to find the byte offset
  // the comparison has to start at. Subtracting a character count from a byte
  // offset, as this used to, lands in the middle of a character.
  size_t start = trimmed_len;
  for (size_t k = 0; k < pattern->ulen; k++) {
    start = prev_rune_start(text, start);
  }

  size_t idx = start, pidx = 0;
  while (pidx < M) {
    int32_t c = next_rune(text, &idx);
    c = fold_rune(c, case_sensitive, normalize);
    if (c != next_rune(pattern, &pidx)) {
      return (fzf_result_t){-1, -1, 0};
    }
  }
  size_t end = trimmed_len;
  int32_t score = calculate_score(case_sensitive, normalize, text, pattern,
                                  start, end, NULL);
  insert_range(pos, start, end);
  return (fzf_result_t){(int32_t)start, (int32_t)end, score};
}

fzf_result_t fzf_equal_match(bool case_sensitive, bool normalize,
                             fzf_string_t *text, fzf_string_t *pattern,
                             fzf_position_t *pos, fzf_slab_t *slab) {
  const size_t M = pattern->ulen;
  if (pattern->len == 0) {
    return (fzf_result_t){-1, -1, 0};
  }

  // Whitespace is ASCII only, so these counts are both bytes and code points.
  size_t trimmed_len = leading_whitespaces(text);
  size_t trimmed_end_len = trailing_whitespaces(text);
  // An all whitespace string is counted from both ends, so clamp before
  // subtracting or the length underflows.
  if (trimmed_end_len > text->len - trimmed_len) {
    trimmed_end_len = text->len - trimmed_len;
  }

  if ((text->ulen - trimmed_len - trimmed_end_len) != M) {
    return (fzf_result_t){-1, -1, 0};
  }

  bool match = true;
  size_t idx = trimmed_len, pidx = 0;
  while (pidx < pattern->len) {
    int32_t c = next_rune(text, &idx);
    int32_t pchar = next_rune(pattern, &pidx);
    c = fold_rune(c, case_sensitive, normalize);
    if (c != pchar) {
      match = false;
      break;
    }
  }
  if (match) {
    insert_range(pos, trimmed_len, idx);
    return (fzf_result_t){(int32_t)trimmed_len, (int32_t)idx,
                          (ScoreMatch + BonusBoundary) * (int32_t)M +
                              (BonusFirstCharMultiplier - 1) * BonusBoundary};
  }
  return (fzf_result_t){-1, -1, 0};
}

static void append_set(fzf_term_set_t *set, fzf_term_t value) {
  if (set->cap == 0) {
    set->cap = 1;
    set->ptr = (fzf_term_t *)malloc(sizeof(fzf_term_t));
  } else if (set->size + 1 > set->cap) {
    set->cap *= 2;
    set->ptr = realloc(set->ptr, sizeof(fzf_term_t) * set->cap);
  }
  set->ptr[set->size] = value;
  set->size++;
}

static void append_pattern(fzf_pattern_t *pattern, fzf_term_set_t *value) {
  if (pattern->cap == 0) {
    pattern->cap = 1;
    pattern->ptr = (fzf_term_set_t **)malloc(sizeof(fzf_term_set_t *));
  } else if (pattern->size + 1 > pattern->cap) {
    pattern->cap *= 2;
    pattern->ptr =
        realloc(pattern->ptr, sizeof(fzf_term_set_t *) * pattern->cap);
  }
  pattern->ptr[pattern->size] = value;
  pattern->size++;
}

#define CALL_ALG(term, input, pos, slab)                                       \
  term->fn((term)->case_sensitive, (term)->normalize, &(input),                \
           (fzf_string_t *)(term)->text, pos, slab)

// TODO(conni2461): REFACTOR
/* assumption (maybe i change that later)
 * - always v2 alg
 * - bool extended always true (thats the whole point of this isn't it)
 */
fzf_pattern_t *fzf_parse_pattern(fzf_case_types case_mode, bool normalize,
                                 char *pattern, bool fuzzy) {
  fzf_pattern_t *pat_obj = (fzf_pattern_t *)malloc(sizeof(fzf_pattern_t));
  memset(pat_obj, 0, sizeof(*pat_obj));

  size_t pat_len = strlen(pattern);
  if (pat_len == 0) {
    return pat_obj;
  }
  pattern = trim_whitespace_left(pattern, &pat_len);
  while (has_suffix(pattern, pat_len, " ", 1) &&
         !has_suffix(pattern, pat_len, "\\ ", 2)) {
    pattern[pat_len - 1] = 0;
    pat_len--;
  }

  char *pattern_copy = str_replace(pattern, "\\ ", "\t");
  const char *delim = " ";
  char *ptr = strtok(pattern_copy, delim);

  fzf_term_set_t *set = (fzf_term_set_t *)malloc(sizeof(fzf_term_set_t));
  memset(set, 0, sizeof(*set));

  bool switch_set = false;
  bool after_bar = false;
  while (ptr != NULL) {
    fzf_algo_t fn = fzf_fuzzy_match_v2;
    bool inv = false;

    size_t len = strlen(ptr);
    str_replace_char(ptr, '\t', ' ');
    char *text = strdup(ptr);

    char *og_str = text;
    size_t lower_len = 0;
    char *lower_text = str_tolower(text, len, &lower_len);
    // Smart case also counts non ASCII uppercase letters.
    bool case_sensitive =
        case_mode == CaseRespect ||
        (case_mode == CaseSmart && strcmp(text, lower_text) != 0);
    // Like fzf, a term that has diacritics of its own matches them exactly.
    bool normalize_term = normalize && is_normalized(lower_text, lower_len);
    if (!case_sensitive) {
      SFREE(text);
      text = lower_text;
      og_str = lower_text;
      len = lower_len;
    } else {
      SFREE(lower_text);
    }
    if (!fuzzy) {
      fn = fzf_exact_match_naive;
    }
    if (set->size > 0 && !after_bar && strcmp(text, "|") == 0) {
      switch_set = false;
      after_bar = true;
      ptr = strtok(NULL, delim);
      SFREE(og_str);
      continue;
    }
    after_bar = false;
    if (has_prefix(text, "!", 1)) {
      inv = true;
      fn = fzf_exact_match_naive;
      text++;
      len--;
    }

    if (strcmp(text, "$") != 0 && has_suffix(text, len, "$", 1)) {
      fn = fzf_suffix_match;
      text[len - 1] = 0;
      len--;
    }

    if (has_prefix(text, "'", 1)) {
      if (fuzzy && !inv) {
        fn = fzf_exact_match_naive;
        text++;
        len--;
      } else {
        fn = fzf_fuzzy_match_v2;
        text++;
        len--;
      }
    } else if (has_prefix(text, "^", 1)) {
      if (fn == fzf_suffix_match) {
        fn = fzf_equal_match;
      } else {
        fn = fzf_prefix_match;
      }
      text++;
      len--;
    }

    if (len > 0) {
      if (switch_set) {
        append_pattern(pat_obj, set);
        set = (fzf_term_set_t *)malloc(sizeof(fzf_term_set_t));
        set->cap = 0;
        set->size = 0;
      }
      // Built after the sigils are stripped, so `ulen` matches `len`. The
      // sigils are single byte ASCII, so `text` still starts on a code point.
      fzf_string_t *text_ptr = (fzf_string_t *)malloc(sizeof(fzf_string_t));
      *text_ptr = fzf_make_string(text, len);
      append_set(set, (fzf_term_t){.fn = fn,
                                   .inv = inv,
                                   .ptr = og_str,
                                   .text = text_ptr,
                                   .case_sensitive = case_sensitive,
                                   .normalize = normalize_term});
      switch_set = true;
    } else {
      SFREE(og_str);
    }

    ptr = strtok(NULL, delim);
  }
  if (set->size > 0) {
    append_pattern(pat_obj, set);
  } else {
    SFREE(set->ptr);
    SFREE(set);
  }
  bool only = true;
  for (size_t i = 0; i < pat_obj->size; i++) {
    fzf_term_set_t *term_set = pat_obj->ptr[i];
    if (term_set->size > 1) {
      only = false;
      break;
    }
    if (term_set->ptr[0].inv == false) {
      only = false;
      break;
    }
  }
  pat_obj->only_inv = only;
  SFREE(pattern_copy);
  return pat_obj;
}

void fzf_free_pattern(fzf_pattern_t *pattern) {
  if (pattern->ptr) {
    for (size_t i = 0; i < pattern->size; i++) {
      fzf_term_set_t *term_set = pattern->ptr[i];
      for (size_t j = 0; j < term_set->size; j++) {
        fzf_term_t *term = &term_set->ptr[j];
        free(term->ptr);
        free(term->text);
      }
      free(term_set->ptr);
      free(term_set);
    }
    free(pattern->ptr);
  }
  SFREE(pattern);
}

int32_t fzf_get_score(const char *text, fzf_pattern_t *pattern,
                      fzf_slab_t *slab) {
  // If the pattern is an empty string then pattern->ptr will be NULL and we
  // basically don't want to filter. Return 1 for telescope
  if (pattern->ptr == NULL) {
    return 1;
  }

  fzf_string_t input = fzf_string_init(text);
  if (pattern->only_inv) {
    int final = 0;
    for (size_t i = 0; i < pattern->size; i++) {
      fzf_term_set_t *term_set = pattern->ptr[i];
      fzf_term_t *term = &term_set->ptr[0];

      final += CALL_ALG(term, input, NULL, slab).score;
    }
    return (final > 0) ? 0 : 1;
  }

  int32_t total_score = 0;
  for (size_t i = 0; i < pattern->size; i++) {
    fzf_term_set_t *term_set = pattern->ptr[i];
    int32_t current_score = 0;
    bool matched = false;
    for (size_t j = 0; j < term_set->size; j++) {
      fzf_term_t *term = &term_set->ptr[j];
      fzf_result_t res = CALL_ALG(term, input, NULL, slab);
      if (res.start >= 0) {
        if (term->inv) {
          continue;
        }
        current_score = res.score;
        matched = true;
        break;
      }

      if (term->inv) {
        current_score = 0;
        matched = true;
      }
    }
    if (matched) {
      total_score += current_score;
    } else {
      total_score = 0;
      break;
    }
  }

  return total_score;
}

fzf_position_t *fzf_get_positions(const char *text, fzf_pattern_t *pattern,
                                  fzf_slab_t *slab) {
  // If the pattern is an empty string then pattern->ptr will be NULL and we
  // basically don't want to filter. Return 1 for telescope
  if (pattern->ptr == NULL) {
    return NULL;
  }

  fzf_string_t input = fzf_string_init(text);
  fzf_position_t *all_pos = fzf_pos_array(0);
  for (size_t i = 0; i < pattern->size; i++) {
    fzf_term_set_t *term_set = pattern->ptr[i];
    bool matched = false;
    for (size_t j = 0; j < term_set->size; j++) {
      fzf_term_t *term = &term_set->ptr[j];
      if (term->inv) {
        // If we have an inverse term we need to check if we have a match, but
        // we are not interested in the positions (for highlights) so to speed
        // this up we can pass in NULL here and don't calculate the positions
        fzf_result_t res = CALL_ALG(term, input, NULL, slab);
        if (res.start < 0) {
          matched = true;
        }
        continue;
      }
      fzf_result_t res =
          CALL_ALG(term, input, all_pos, slab);
      if (res.start >= 0) {
        matched = true;
        break;
      }
    }
    if (!matched) {
      fzf_free_positions(all_pos);
      return NULL;
    }
  }
  return all_pos;
}

void fzf_free_positions(fzf_position_t *pos) {
  if (pos) {
    SFREE(pos->data);
    free(pos);
  }
}

fzf_slab_t *fzf_make_slab(fzf_slab_config_t config) {
  fzf_slab_t *slab = (fzf_slab_t *)malloc(sizeof(fzf_slab_t));
  memset(slab, 0, sizeof(*slab));

  slab->I16.data = (int16_t *)malloc(config.size_16 * sizeof(int16_t));
  memset(slab->I16.data, 0, config.size_16 * sizeof(*slab->I16.data));
  slab->I16.cap = config.size_16;
  slab->I16.size = 0;
  slab->I16.allocated = true;

  slab->I32.data = (int32_t *)malloc(config.size_32 * sizeof(int32_t));
  memset(slab->I32.data, 0, config.size_32 * sizeof(*slab->I32.data));
  slab->I32.cap = config.size_32;
  slab->I32.size = 0;
  slab->I32.allocated = true;

  return slab;
}

fzf_slab_t *fzf_make_default_slab(void) {
  return fzf_make_slab((fzf_slab_config_t){(size_t)100 * 1024, 2048});
}

void fzf_free_slab(fzf_slab_t *slab) {
  if (slab) {
    free(slab->I16.data);
    free(slab->I32.data);
    free(slab);
  }
}
