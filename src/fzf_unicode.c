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

/* char_class_of_non_ascii() for U+0080..U+04FF, two bits per code point from
 * the low bits up. No code point in this range is a CharNumber, so every class
 * fits. test/harness.c checks the table against the function. */
const uint64_t char_class_bits[(CASE_TABLE_END - 0x80) / 32] = {
    0x0000000000000000, 0x0000000000000000, 0xeaaa2aaaaaaaaaaa,
    0x5555155555555555, 0x6666666666666666, 0x999b666f66666666,
    0x66666666666d9999, 0xd99a666666666666, 0xdfd6ffdbedbdb66d,
    0x76f699bdb6fdb666, 0x6599999999e79eff, 0x6666b67b66666666,
    0x6666666666666666, 0xf9bfff666666666e, 0xffffffff66666f9b,
    0xffffffffffffffff, 0xffffffdfffffffff, 0x00000000ffffffff,
    0x0000000000000000, 0x0000000000000000, 0x0000000000000000,
    0x0000000000000000, 0x0000000000000000, 0xb57f6f6600000000,
    0xaaaaaaabaeeaefff, 0x5555555755aaaaba, 0x66667ff795555575,
    0xab69be5f66666666, 0xaaaaaaaaaaaaaaaa, 0x55555555aaaaaaaa,
    0x5555555555555555, 0x6666666666666666, 0x66666666666ffff6,
    0x6666666666666666, 0x6666666666666666, 0x6666666666666666,
};
