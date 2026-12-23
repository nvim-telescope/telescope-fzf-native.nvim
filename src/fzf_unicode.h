#ifndef FZF_UNICODE_H_
#define FZF_UNICODE_H_

#include "fzf.h"
#include "fzf_internal.h"

/* Defined in fzf_unicode_tables.c. */
int32_t utf8_tolower_table(int32_t cp);
int32_t utf8_toupper_table(int32_t cp);
int32_t normalize_rune_table(int32_t cp);

char_class char_class_of_non_ascii(int32_t cp);

/* The case tables map no code point from here up. */
#define CASE_TABLE_END 0x500

extern const uint64_t char_class_bits[(CASE_TABLE_END - 0x80) / 32];

/* Hot path wrappers. They handle ASCII inline and call a table only for code
 * points it maps. */
static inline int32_t utf8_tolower(int32_t cp) {
  if (cp < 0x80) {
    return (cp >= 'A' && cp <= 'Z') ? cp + 32 : cp;
  }
  return cp < CASE_TABLE_END ? utf8_tolower_table(cp) : cp;
}

static inline int32_t utf8_toupper(int32_t cp) {
  if (cp < 0x80) {
    return (cp >= 'a' && cp <= 'z') ? cp - 32 : cp;
  }
  return cp < CASE_TABLE_END ? utf8_toupper_table(cp) : cp;
}

static inline int32_t normalize_rune(int32_t cp) {
  // The table maps U+00C0..U+036F and U+1D00..U+2184.
  if (cp < 0x00c0 || cp > 0x2184 || (cp > 0x036f && cp < 0x1d00)) {
    return cp;
  }
  return normalize_rune_table(cp);
}

/* Fold a text code point the way the pattern was folded. Normalizing first
 * also lowercases code points like U+0130, which utf8_tolower does not map. */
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

static inline char_class char_class_of(int32_t cp) {
  if (cp <= UNICODE_MAXASCII) {
    return char_class_of_ascii(cp);
  }
  if (cp < CASE_TABLE_END) {
    uint32_t i = (uint32_t)cp - 0x80;
    return (char_class)(char_class_bits[i / 32] >> (i % 32 * 2) & 3);
  }
  return char_class_of_non_ascii(cp);
}

#endif // FZF_UNICODE_H_
