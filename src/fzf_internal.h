#ifndef FZF_INTERNAL_H_
#define FZF_INTERNAL_H_

#include "fzf.h"

#include <stdlib.h>

/* Helpers shared by the implementation files: allocation macros, slice
 * helpers and the scoring enums.
 *
 * The slice functions are `static inline` because not every includer uses all
 * of them, and plain `static` fails -Wunused-function in the -Werror build. */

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

static inline int16_t max16(int16_t a, int16_t b) {
  return (a > b) ? a : b;
}

static inline size_t min64u(size_t a, size_t b) {
  return (a < b) ? a : b;
}

#endif // FZF_INTERNAL_H_
