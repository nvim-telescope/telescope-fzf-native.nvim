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

#define gen_simple_slice(name, type)                                           \
  typedef struct {                                                             \
    type *data;                                                                \
    size_t size;                                                               \
  } name##_slice_t;                                                            \
  static inline name##_slice_t slice_##name(type *input, size_t from,          \
                                            size_t to) {                       \
    return (name##_slice_t){.data = input + from, .size = to - from};          \
  }

#define gen_slice(name, type)                                                  \
  gen_simple_slice(name, type);                                                \
  static inline name##_slice_t slice_##name##_right(type *input, size_t to) {  \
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

static inline int16_t max16(int16_t a, int16_t b) {
  return (a > b) ? a : b;
}

static inline size_t min64u(size_t a, size_t b) {
  return (a < b) ? a : b;
}

#endif // FZF_INTERNAL_H_
