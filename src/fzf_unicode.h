#ifndef FZF_UNICODE_H_
#define FZF_UNICODE_H_

#include "fzf.h"
#include "fzf_internal.h"

/* Defined in fzf_unicode_tables.c. */
int32_t utf8_tolower_table(int32_t cp);
int32_t utf8_toupper_table(int32_t cp);
int32_t normalize_rune_table(int32_t cp);

char_class char_class_of_non_ascii(int32_t cp);

/* Hot path wrappers. ASCII is handled inline, other code points call into the
 * tables. */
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

static inline int32_t normalize_rune(int32_t cp) {
  if (cp < 0x00c0 || cp > 0x2184) {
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
  return char_class_of_non_ascii(cp);
}

#endif // FZF_UNICODE_H_
