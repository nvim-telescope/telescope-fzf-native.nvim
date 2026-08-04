// Character classification for code points above ASCII.

#include "fzf_unicode.h"

#include <stdbool.h>

static bool utf8_islower(int32_t cp) {
  return cp != utf8_toupper(cp);
}

static bool utf8_isupper(int32_t cp) {
  return cp != utf8_tolower(cp);
}

/* Approximation of unicode.IsNumber for common decimal blocks. */
static bool rune_is_number(int32_t cp) {
  return (cp >= 0x0660 && cp <= 0x0669) || // Arabic-Indic
         (cp >= 0x06f0 && cp <= 0x06f9) || // extended Arabic-Indic
         (cp >= 0x0966 && cp <= 0x096f) || // Devanagari
         (cp >= 0x0e50 && cp <= 0x0e59) || // Thai
         (cp >= 0xff10 && cp <= 0xff19);   // fullwidth
}

/* Approximation of (IsPunct || IsSymbol || IsMark || IsControl) for cp >= 0x80.
 * Anything not listed counts as a letter. Treating caseless scripts such as CJK
 * as non-word would give every character a word boundary bonus. */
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

/* Stand-in for Go's unicode.IsLower, IsUpper, IsNumber and IsLetter. Case is
 * exact for the scripts in the case tables, which are Latin, Greek and
 * Cyrillic. Caseless scripts such as CJK, Hebrew and Arabic become CharLetter,
 * like in fzf. */
char_class char_class_of_non_ascii(int32_t cp) {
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
