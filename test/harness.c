// A dependency free test harness. Unlike test/test.c it does not need
// `examiner`, so it builds anywhere and runs under sanitizers.
//
//   make harness            # build + run under ASan/UBSan
//   make harness-valgrind   # build + run under valgrind
//   make harness-nosimd     # same as harness, with the scalar fallback
//
// It runs:
//   1. regression tests for out of bounds reads,
//   2. UTF-8 behaviour tests,
//   3. a fuzz loop that checks invariants over random bytes, most importantly
//      that reported positions never split a code point,
//   4. SIMD helpers against their scalar references.
//
// `--dump` prints scores and positions for a fixed corpus. Diff the output
// before and after a refactor to confirm behaviour is unchanged.

#include "fzf.h"
#include "fzf_internal.h"
#include "fzf_simd.h"
#include "fzf_unicode.h"

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures = 0;
static int checks = 0;

#define CHECK(cond)                                                            \
  do {                                                                         \
    checks++;                                                                  \
    if (!(cond)) {                                                             \
      failures++;                                                              \
      printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                   \
    }                                                                          \
  } while (0)

#define CHECK_EQ(expected, actual)                                             \
  do {                                                                         \
    checks++;                                                                  \
    long long e_ = (long long)(expected);                                      \
    long long a_ = (long long)(actual);                                        \
    if (e_ != a_) {                                                            \
      failures++;                                                              \
      printf("FAIL %s:%d: %s == %s (expected %lld, got %lld)\n", __FILE__,     \
             __LINE__, #expected, #actual, e_, a_);                            \
    }                                                                          \
  } while (0)

// Runs the block once without a slab and once with one, like test/test.c.
#define call_alg(alg, case_sensitive, normalize, txt, pat, block)              \
  do {                                                                         \
    {                                                                          \
      fzf_position_t *pos = fzf_pos_array(0);                                  \
      fzf_string_t text = fzf_string_init(txt);                                \
      fzf_string_t pattern = fzf_string_init(pat);                             \
      fzf_result_t res =                                                       \
          alg(case_sensitive, normalize, &text, &pattern, pos, NULL);          \
      block;                                                                   \
      fzf_free_positions(pos);                                                 \
    }                                                                          \
    {                                                                          \
      fzf_slab_t *slab = fzf_make_default_slab();                              \
      fzf_position_t *pos = fzf_pos_array(0);                                  \
      fzf_string_t text = fzf_string_init(txt);                                \
      fzf_string_t pattern = fzf_string_init(pat);                             \
      fzf_result_t res =                                                       \
          alg(case_sensitive, normalize, &text, &pattern, pos, slab);          \
      block;                                                                   \
      fzf_free_positions(pos);                                                 \
      fzf_free_slab(slab);                                                     \
    }                                                                          \
  } while (0)

static bool pos_contains(fzf_position_t *pos, uint32_t v) {
  if (!pos) {
    return false;
  }
  for (size_t i = 0; i < pos->size; i++) {
    if (pos->data[i] == v) {
      return true;
    }
  }
  return false;
}

/* ------------------------------------------------------------------------ */
/* 1. Out of bounds read regressions                                        */
/* ------------------------------------------------------------------------ */

static void test_crash_regressions(void) {
  // trailing_whitespaces() must not read data[SIZE_MAX] on an empty string.
  call_alg(fzf_suffix_match, false, false, "", "a", {
    CHECK_EQ(-1, res.start);
    CHECK_EQ(-1, res.end);
  });
  call_alg(fzf_equal_match, false, false, "", "a",
           { CHECK_EQ(-1, res.start); });

  // The leading and trailing scans both count an all whitespace string, which
  // must not underflow the length in equal_match.
  call_alg(fzf_equal_match, false, false, "   ", "a",
           { CHECK_EQ(-1, res.start); });
  call_alg(fzf_suffix_match, false, false, "   ", "a",
           { CHECK_EQ(-1, res.start); });

  // A pattern longer than the text must not index data[idx + SIZE_MAX].
  call_alg(fzf_suffix_match, false, false, "ab", "abc",
           { CHECK_EQ(-1, res.start); });
  call_alg(fzf_suffix_match, false, false, "a", "abcdef",
           { CHECK_EQ(-1, res.start); });
  call_alg(fzf_prefix_match, false, false, "", "a",
           { CHECK_EQ(-1, res.start); });

  // Empty text through the full public entry points.
  fzf_slab_t *slab = fzf_make_default_slab();
  const char *pats[] = {"a", "'a", "^a", "a$", "^a$", "!a", "a b", NULL};
  for (size_t i = 0; pats[i]; i++) {
    char buf[16];
    snprintf(buf, sizeof(buf), "%s", pats[i]);
    fzf_pattern_t *p = fzf_parse_pattern(CaseSmart, false, buf, true);
    const char *texts[] = {"", " ", "   ", "\t", "a", NULL};
    for (size_t j = 0; texts[j]; j++) {
      fzf_get_score(texts[j], p, slab);
      fzf_position_t *pos = fzf_get_positions(texts[j], p, slab);
      fzf_free_positions(pos);
    }
    fzf_free_pattern(p);
  }
  fzf_free_slab(slab);
}

/* ------------------------------------------------------------------------ */
/* 2. UTF-8 behaviour                                                        */
/* ------------------------------------------------------------------------ */

static void test_utf8(void) {
  // A matched multi byte code point reports all of its bytes, so telescope
  // highlights the whole glyph.
  call_alg(fzf_fuzzy_match_v2, true, false,
           "a\xc3\xa4"
           "b",
           "\xc3\xa4", {
             CHECK_EQ(1, res.start);
             CHECK_EQ(3, res.end);
             CHECK_EQ(2, pos->size);
             CHECK(pos_contains(pos, 1));
             CHECK(pos_contains(pos, 2));
           });

  // Same match, 4 byte code point.
  call_alg(fzf_fuzzy_match_v2, true, false,
           "a\xf0\x9f\x98\x80"
           "b",
           "\xf0\x9f\x98\x80", {
             CHECK_EQ(1, res.start);
             CHECK_EQ(5, res.end);
             CHECK_EQ(4, pos->size);
             for (uint32_t b = 1; b < 5; b++) {
               CHECK(pos_contains(pos, b));
             }
           });

  // Scores are per code point and positions are per byte. "a-b" and
  // "a<emoji>b" have the same character classes, so they score the same.
  int32_t ascii_score = 0, emoji_score = 0;
  call_alg(fzf_fuzzy_match_v2, true, false, "a-b", "ab", {
    ascii_score = res.score;
    CHECK(pos_contains(pos, 0));
    CHECK(pos_contains(pos, 2));
  });
  call_alg(fzf_fuzzy_match_v2, true, false,
           "a\xf0\x9f\x98\x80"
           "b",
           "ab", {
             emoji_score = res.score;
             CHECK(pos_contains(pos, 0));
             CHECK(pos_contains(pos, 5));
           });
  CHECK_EQ(ascii_score, emoji_score);

  // Case insensitive matching of non ASCII, "Ä" matches "ä".
  call_alg(fzf_exact_match_naive, false, false, "\xc3\x84nderung",
           "\xc3\xa4nderung", {
             CHECK_EQ(0, res.start);
             CHECK_EQ(9, res.end);
             CHECK_EQ(9, pos->size);
           });

  // Prefix / suffix / equal with multi byte text.
  call_alg(fzf_prefix_match, true, false,
           "\xe6\x97\xa5\xe6\x9c\xac\xe8\xaa\x9e.txt",
           "\xe6\x97\xa5\xe6\x9c\xac", {
             CHECK_EQ(0, res.start);
             CHECK_EQ(6, res.end);
             CHECK_EQ(6, pos->size);
           });
  call_alg(fzf_suffix_match, false, false, "src/\xe6\x97\xa5\xe6\x9c\xac.lua",
           ".lua", {
             CHECK_EQ(10, res.start);
             CHECK_EQ(14, res.end);
           });
  call_alg(fzf_equal_match, true, false, "\xe6\x97\xa5\xe6\x9c\xac\xe8\xaa\x9e",
           "\xe6\x97\xa5\xe6\x9c\xac\xe8\xaa\x9e", {
             CHECK_EQ(0, res.start);
             CHECK_EQ(9, res.end);
           });

  // Normalization: "danco" matches "Danço" only when normalize is on.
  call_alg(fzf_exact_match_naive, false, true, "Dan\xc3\xa7o", "danco", {
    CHECK_EQ(0, res.start);
    CHECK_EQ(6, res.end);
  });
  call_alg(fzf_exact_match_naive, false, false, "Dan\xc3\xa7o", "danco",
           { CHECK_EQ(-1, res.start); });
  call_alg(fzf_prefix_match, false, true, "Dan\xc3\xa7o", "danco", {
    CHECK_EQ(0, res.start);
    CHECK_EQ(6, res.end);
  });
  call_alg(fzf_suffix_match, false, true, "Dan\xc3\xa7o", "danco", {
    CHECK_EQ(0, res.start);
    CHECK_EQ(6, res.end);
  });
  call_alg(fzf_equal_match, false, true, "Dan\xc3\xa7o", "danco", {
    CHECK_EQ(0, res.start);
    CHECK_EQ(6, res.end);
  });
  call_alg(fzf_fuzzy_match_v1, false, true, "Dan\xc3\xa7o", "danco", {
    CHECK_EQ(0, res.start);
    CHECK_EQ(6, res.end);
  });
  call_alg(fzf_fuzzy_match_v2, false, true, "Dan\xc3\xa7o", "danco", {
    CHECK_EQ(0, res.start);
    CHECK_EQ(6, res.end);
  });

  // Malformed input must not crash or produce false matches.
  call_alg(fzf_fuzzy_match_v2, false, false, "caf\xe9", "cf",
           { CHECK_EQ(0, res.start); });
  call_alg(fzf_fuzzy_match_v2, false, false, "ab\xc3", "ab", {
    CHECK_EQ(0, res.start);
    CHECK_EQ(2, res.end);
  });
  call_alg(fzf_fuzzy_match_v2, false, false,
           "\x80\x80"
           "abc",
           "abc", { CHECK_EQ(2, res.start); });
  // The overlong encoding of '/' must not be decoded as '/'.
  call_alg(fzf_exact_match_naive, true, false, "\xc0\xaf", "/",
           { CHECK_EQ(-1, res.start); });

  // Whitespace trimming with multi byte content.
  call_alg(fzf_suffix_match, false, false, "\xc3\xa4", "\xc3\xa4", {
    CHECK_EQ(0, res.start);
    CHECK_EQ(2, res.end);
  });
  call_alg(fzf_equal_match, false, false, " danco ", "danco", {
    CHECK_EQ(1, res.start);
    CHECK_EQ(6, res.end);
  });

  // char_class_of() reads these from a table.
  for (int32_t cp = 0x80; cp < CASE_TABLE_END; cp++) {
    CHECK_EQ(char_class_of_non_ascii(cp), char_class_of(cp));
  }
}

static void test_utf8_pattern(void) {
  fzf_slab_t *slab = fzf_make_default_slab();

  // Non ASCII smart case: an uppercase non ASCII pattern is case sensitive.
  char upper[] = "\xc3\x84";
  fzf_pattern_t *p = fzf_parse_pattern(CaseSmart, false, upper, true);
  CHECK(p->size == 1);
  CHECK(p->ptr[0]->ptr[0].case_sensitive);
  fzf_string_t *t = (fzf_string_t *)p->ptr[0]->ptr[0].text;
  CHECK_EQ(2, t->len);
  CHECK_EQ(1, t->ulen);
  fzf_free_pattern(p);

  // Ignore case lowers the pattern through the Unicode table.
  char upper2[] = "\xc3\x84";
  p = fzf_parse_pattern(CaseIgnore, false, upper2, true);
  CHECK(!p->ptr[0]->ptr[0].case_sensitive);
  CHECK_EQ(0,
           strcmp("\xc3\xa4", ((fzf_string_t *)p->ptr[0]->ptr[0].text)->data));
  CHECK(fzf_get_score("\xc3\x84nderung", p, slab) > 0);
  CHECK(fzf_get_score("\xc3\xa4nderung", p, slab) > 0);
  fzf_free_pattern(p);

  // normalize passed through fzf_parse_pattern.
  char cafe[] = "cafe";
  p = fzf_parse_pattern(CaseSmart, true, cafe, true);
  CHECK(fzf_get_score("caf\xc3\xa9", p, slab) > 0);
  fzf_position_t *pos = fzf_get_positions("caf\xc3\xa9", p, slab);
  CHECK(pos != NULL);
  if (pos) {
    // 4 code points, 5 bytes: the two bytes of "é" are both reported.
    CHECK_EQ(5, pos->size);
    CHECK(pos_contains(pos, 3));
    CHECK(pos_contains(pos, 4));
    fzf_free_positions(pos);
  }
  fzf_free_pattern(p);

  char cafe2[] = "cafe";
  p = fzf_parse_pattern(CaseSmart, false, cafe2, true);
  CHECK_EQ(0, fzf_get_score("caf\xc3\xa9", p, slab));
  fzf_free_pattern(p);

  // Like fzf, a term with diacritics of its own is not normalized.
  char danco[] = "dan\xc3\xa7o";
  p = fzf_parse_pattern(CaseSmart, true, danco, true);
  CHECK_EQ(0, fzf_get_score("Danco", p, slab));
  CHECK(fzf_get_score("Dan\xc3\xa7o", p, slab) > 0);
  fzf_free_pattern(p);

  // U+0130 has no lowercase mapping in utf8_tolower but normalizes to 'I'.
  char istanbul[] = "istanbul";
  p = fzf_parse_pattern(CaseSmart, true, istanbul, true);
  CHECK(fzf_get_score("\xc4\xb0stanbul", p, slab) > 0);
  fzf_free_pattern(p);

  fzf_free_slab(slab);
}

/* ------------------------------------------------------------------------ */
/* 3. Fuzzing: structural invariants over arbitrary bytes                    */
/* ------------------------------------------------------------------------ */

static uint32_t rng_state = 0x12345678u;
static uint32_t rng(void) {
  rng_state ^= rng_state << 13;
  rng_state ^= rng_state >> 17;
  rng_state ^= rng_state << 5;
  return rng_state;
}

// ASCII weighted toward word boundary bytes. The vector paths only run on
// all-ASCII input, which random_string() rarely produces.
static void random_ascii_bytes(char *buf, size_t n) {
  for (size_t i = 0; i < n; i++) {
    uint32_t r = rng() % 10;
    buf[i] = (char)(r < 4   ? 'a' + (rng() % 26)
                    : r < 6 ? 'A' + (rng() % 26)
                    : r < 7 ? '0' + (rng() % 10)
                    : r < 9 ? "/._- :"[rng() % 6]
                            : 0x20 + (rng() % 0x5f));
  }
}

static void random_ascii_string(char *buf, size_t cap) {
  size_t len = rng() % (cap - 1);
  random_ascii_bytes(buf, len);
  buf[len] = '\0';
}

// Builds a string mixing ASCII, well formed multi byte sequences and
// deliberately truncated ones.
static void random_string(char *buf, size_t cap) {
  size_t len = rng() % (cap - 5);
  size_t i = 0;
  while (i < len) {
    uint32_t r = rng() % 100;
    if (r < 45) {
      buf[i++] = (char)(0x20 + (rng() % 0x5f)); // printable ASCII
    } else if (r < 55) {
      buf[i++] = (char)(rng() % 0x80); // any ASCII incl. control
    } else if (r < 70) {               // well formed 2 byte
      buf[i++] = (char)(0xc2 + (rng() % 0x1e));
      buf[i++] = (char)(0x80 + (rng() % 0x40));
    } else if (r < 80) { // well formed 3 byte
      buf[i++] = (char)(0xe0 + (rng() % 0x10));
      buf[i++] = (char)(0x80 + (rng() % 0x40));
      buf[i++] = (char)(0x80 + (rng() % 0x40));
    } else if (r < 88) { // well formed 4 byte
      buf[i++] = (char)(0xf0 + (rng() % 0x05));
      buf[i++] = (char)(0x80 + (rng() % 0x40));
      buf[i++] = (char)(0x80 + (rng() % 0x40));
      buf[i++] = (char)(0x80 + (rng() % 0x40));
    } else { // garbage: lone continuations, truncated leads, invalid leads
      buf[i++] = (char)(0x80 + (rng() % 0x80));
    }
  }
  buf[i] = '\0';
}

static int reported = 0;

static void hexdump(const char *label, const char *s) {
  printf("  %s = \"", label);
  for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
    if (*p >= 0x20 && *p < 0x7f) {
      printf("%c", *p);
    } else {
      printf("\\x%02x", *p);
    }
  }
  printf("\"\n");
}

#define INV(cond, why)                                                         \
  do {                                                                         \
    checks++;                                                                  \
    if (!(cond)) {                                                             \
      failures++;                                                              \
      if (reported++ < 8) {                                                    \
        printf("FAIL [%s] %s (%s)\n", label, why, #cond);                      \
        hexdump("text", text);                                                 \
        hexdump("pat ", pat);                                                  \
        printf("  start=%d end=%d score=%d\n", res.start, res.end, res.score); \
      }                                                                        \
    }                                                                          \
  } while (0)

/* Independent copy of the library's decoding rules. `start_of[i]` is the byte
 * offset of the code point containing byte i. Like utf8_decode, each malformed
 * byte stands alone, including those of overlong encodings. */
static void code_point_bounds(const char *text, size_t len, size_t *start_of) {
  const unsigned char *u = (const unsigned char *)text;
  size_t i = 0;
  while (i < len) {
    size_t w = 1;
    unsigned char b = u[i];
    if (b >= 0xc2 && b <= 0xdf) {
      if (i + 1 < len && (u[i + 1] & 0xc0) == 0x80) {
        w = 2;
      }
    } else if (b >= 0xe0 && b <= 0xef) {
      if (i + 2 < len && (u[i + 1] & 0xc0) == 0x80 &&
          (u[i + 2] & 0xc0) == 0x80) {
        long cp =
            ((b & 0x0f) << 12) | ((u[i + 1] & 0x3f) << 6) | (u[i + 2] & 0x3f);
        if (cp >= 0x800 && !(cp >= 0xd800 && cp <= 0xdfff)) {
          w = 3;
        }
      }
    } else if (b >= 0xf0 && b <= 0xf4) {
      if (i + 3 < len && (u[i + 1] & 0xc0) == 0x80 &&
          (u[i + 2] & 0xc0) == 0x80 && (u[i + 3] & 0xc0) == 0x80) {
        long cp = ((long)(b & 0x07) << 18) | ((long)(u[i + 1] & 0x3f) << 12) |
                  ((u[i + 2] & 0x3f) << 6) | (u[i + 3] & 0x3f);
        if (cp >= 0x10000 && cp <= 0x10ffff) {
          w = 4;
        }
      }
    }
    for (size_t k = 0; k < w; k++) {
      start_of[i + k] = i;
    }
    i += w;
  }
}

static void check_invariants(const char *label, const char *text,
                             const char *pat, fzf_result_t res,
                             fzf_position_t *pos) {
  size_t len = strlen(text);
  size_t *start_of = len ? (size_t *)malloc(len * sizeof(size_t)) : NULL;
  code_point_bounds(text, len, start_of);

  if (res.start >= 0) {
    INV(res.start <= res.end, "start after end");
    INV((size_t)res.end <= len, "end past text");
    // start/end must land on code point boundaries.
    if ((size_t)res.start < len) {
      INV(start_of[res.start] == (size_t)res.start,
          "start splits a code point");
    }
    if (res.end >= 0 && (size_t)res.end < len) {
      INV(start_of[res.end] == (size_t)res.end, "end splits a code point");
    }
  }

  if (!pos) {
    free(start_of);
    return;
  }
  for (size_t i = 0; i < pos->size; i++) {
    uint32_t b = pos->data[i];
    INV(b < len, "position past text");
    if (b >= len) {
      continue;
    }
    // A reported byte of a multi byte code point comes with all its other
    // bytes, so a highlight never splits a glyph.
    size_t s = start_of[b];
    size_t e = s;
    while (e < len && start_of[e] == s) {
      e++;
    }
    for (size_t k = s; k < e; k++) {
      INV(pos_contains(pos, (uint32_t)k), "position splits a code point");
    }
  }
  free(start_of);
}

/* Builds a pattern from whole characters of `text`, so it matches and the
 * backtrace and position code run. Random patterns almost never match. */
static void pattern_from_text(const char *text, char *pat, size_t cap) {
  size_t len = strlen(text);
  if (len == 0) {
    pat[0] = '\0';
    return;
  }
  size_t *start_of = (size_t *)malloc(len * sizeof(size_t));
  code_point_bounds(text, len, start_of);

  size_t want = 1 + rng() % 4;
  size_t o = 0;
  size_t at = 0;
  for (size_t k = 0; k < want && at < len; k++) {
    at += rng() % 8; // skip ahead, so the pattern is a subsequence
    if (at >= len) {
      break;
    }
    size_t s = start_of[at];
    size_t e = s;
    while (e < len && start_of[e] == s) {
      e++;
    }
    if (o + (e - s) + 1 >= cap) {
      break;
    }
    memcpy(pat + o, text + s, e - s);
    o += e - s;
    at = e;
  }
  pat[o] = '\0';
  free(start_of);
}

/* Copies `s` into an exact sized heap block without a terminator, so ASan
 * catches a vector load past the end. */
static fzf_string_t exact_string(const char *s, char **owned) {
  size_t len = strlen(s);
  char *buf = (char *)malloc(len ? len : 1);
  memcpy(buf, s, len);
  *owned = buf;
  return fzf_make_string(buf, len);
}

static void fuzz(int iterations) {
  fzf_slab_t *slab = fzf_make_default_slab();
  // Spans several vector chunks.
  char text[160];
  char pat[24];

  for (int it = 0; it < iterations; it++) {
    // random_string covers decoding and malformed bytes, random_ascii_string
    // covers the vector paths.
    if (it % 2 == 0) {
      random_ascii_string(text, sizeof(text));
    } else {
      random_string(text, sizeof(text));
    }
    // Half the time derive the pattern from the text so it actually matches.
    if (it % 2 == 0) {
      pattern_from_text(text, pat, sizeof(pat));
    } else {
      random_string(pat, sizeof(pat));
    }

    for (int cs = 0; cs < 2; cs++) {
      for (int nrm = 0; nrm < 2; nrm++) {
        char *town = NULL, *pown = NULL;
        fzf_string_t t = exact_string(text, &town);
        fzf_string_t p = exact_string(pat, &pown);
        static const char *names[] = {"v1",     "v2",     "exact",
                                      "prefix", "suffix", "equal"};
        fzf_result_t (*algs[])(bool, bool, fzf_string_t *, fzf_string_t *,
                               fzf_position_t *, fzf_slab_t *) = {
            fzf_fuzzy_match_v1, fzf_fuzzy_match_v2, fzf_exact_match_naive,
            fzf_prefix_match,   fzf_suffix_match,   fzf_equal_match};
        for (size_t a = 0; a < sizeof(algs) / sizeof(algs[0]); a++) {
          fzf_position_t *pos = fzf_pos_array(0);
          fzf_result_t res = algs[a](cs, nrm, &t, &p, pos, slab);
          check_invariants(names[a], text, pat, res, pos);
          fzf_free_positions(pos);

          // Again with pos == NULL, as fzf_get_score calls them. v2 still
          // walks its backtrace to find the match start.
          fzf_result_t res_nopos = algs[a](cs, nrm, &t, &p, NULL, slab);
          check_invariants(names[a], text, pat, res_nopos, NULL);
          CHECK(res.start == res_nopos.start);
          CHECK(res.end == res_nopos.end);
          CHECK(res.score == res_nopos.score);
        }
        free(town);
        free(pown);
      }
    }

    // Public entry points, which also run parse_pattern.
    char pcopy[24];
    snprintf(pcopy, sizeof(pcopy), "%s", pat);
    fzf_pattern_t *parsed = fzf_parse_pattern(CaseSmart, it % 2, pcopy, true);
    fzf_get_score(text, parsed, slab);
    fzf_position_t *pos = fzf_get_positions(text, parsed, slab);
    if (pos) {
      fzf_result_t dummy = {0, 0, 0};
      check_invariants("parsed", text, pat, dummy, pos);
      fzf_free_positions(pos);
    }
    fzf_free_pattern(parsed);
  }
  fzf_free_slab(slab);
}

/* ------------------------------------------------------------------------ */
/* 4. SIMD paths, against their scalar references                            */
/* ------------------------------------------------------------------------ */

/* Buffers are malloc'd at exactly the length under test with no terminator, so
 * ASan catches a vector load that runs past the end. Lengths sweep past two
 * vector widths to cover the overlapping last load. */
static void test_simd(void) {
  enum { MAXN = 2 * FZF_SIMD_W + 8 };

  for (size_t n = 0; n <= MAXN; n++) {
    for (int trial = 0; trial < 24; trial++) {
      char *buf = (char *)malloc(n ? n : 1);
      char *ascii = (char *)malloc(n ? n : 1);
      for (size_t i = 0; i < n; i++) {
        buf[i] = (char)(rng() & 0xff);
      }
      random_ascii_bytes(ascii, n);

      // Both cases of a letter, then one ASCII byte, then any byte.
      for (int k = 0; k < 3; k++) {
        unsigned char a = k == 0   ? (unsigned char)('a' + (rng() % 26))
                          : k == 1 ? (unsigned char)(rng() % 0x80)
                                   : (unsigned char)(rng() & 0xff);
        unsigned char b = k == 0 ? (unsigned char)(a - 32) : a;
        size_t from = rng() % (n + 1);
        CHECK_EQ(fzf_find2_scalar(buf, n, from, a, b),
                 fzf_find2(buf, n, from, a, b));
        CHECK_EQ(fzf_find2_scalar(ascii, n, from, a, b),
                 fzf_find2(ascii, n, from, a, b));
        CHECK_EQ(fzf_rfind2_scalar(buf, n, from, a, b),
                 fzf_rfind2(buf, n, from, a, b));
        CHECK_EQ(fzf_rfind2_scalar(ascii, n, from, a, b),
                 fzf_rfind2(ascii, n, from, a, b));
      }

      // Code points from a small alphabet, so matches are common. The
      // padding past n is what fzf_gap_run() may touch.
      size_t padded = n + FZF_GAP_PAD;
      int32_t *t = (int32_t *)malloc(padded * sizeof(int32_t));
      int16_t *h = (int16_t *)malloc(padded * sizeof(int16_t));
      int16_t *c = (int16_t *)malloc(padded * sizeof(int16_t));
      int16_t *href = (int16_t *)malloc((n ? n : 1) * sizeof(int16_t));
      int16_t *cref = (int16_t *)malloc((n ? n : 1) * sizeof(int16_t));
      for (size_t i = 0; i < padded; i++) {
        t[i] = (int32_t)(rng() % 12);
      }
      int32_t pc = (int32_t)(rng() % 16);
      CHECK_EQ(fzf_find_i32_scalar(t, n, pc), fzf_find_i32(t, n, pc));
      int32_t first = (int32_t)(rng() % 48) - 4;
      size_t run = fzf_gap_run(t, h, c, n, pc, first);
      CHECK_EQ(fzf_gap_run_scalar(t, href, cref, n, pc, first), run);
      for (size_t i = 0; i < run; i++) {
        CHECK_EQ(href[i], h[i]);
        CHECK_EQ(0, c[i]);
      }
      free(t);
      free(h);
      free(c);
      free(href);
      free(cref);

      CHECK_EQ(fzf_first_high_bit_scalar(buf, n), fzf_first_high_bit(buf, n));
      CHECK_EQ(fzf_first_high_bit_scalar(ascii, n),
               fzf_first_high_bit(ascii, n));

      // Compare fzf_phase1_chunk() with fold_rune() and bonus_for().
      size_t whole = n / FZF_SIMD_W * FZF_SIMD_W;
      for (int cs = 0; cs < 2 && whole > 0; cs++) {
        int32_t *t = (int32_t *)malloc(whole * sizeof(int32_t));
        int16_t *b = (int16_t *)malloc(whole * sizeof(int16_t));
        char_class carry = CharNonWord;
        size_t done = 0;
        for (size_t o = 0; o < whole; o += FZF_SIMD_W) {
          done += fzf_phase1_chunk(ascii + o, t + o, b + o, &carry, cs);
        }
        char_class prev = CharNonWord;
        for (size_t i = 0; i < done; i++) {
          int32_t c = (unsigned char)ascii[i];
          char_class cls = char_class_of(c);
          CHECK_EQ(fold_rune(c, cs, false), t[i]);
          CHECK_EQ(bonus_for(prev, cls), b[i]);
          prev = cls;
        }
        if (done > 0) {
          CHECK_EQ(prev, carry);
        }
        free(t);
        free(b);
      }

      free(buf);
      free(ascii);
    }
  }
}

/* ------------------------------------------------------------------------ */
/* Golden dump                                                               */
/* ------------------------------------------------------------------------ */

static const char *corpus[] = {
    "fzf", "src/fzf.c", "src/fzf.h", "lua/fzf_lib.lua",
    "lua/telescope/_extensions/fzf.lua", "README.md", "main.c", "fz/noooo",
    "build/libfzf", "test/test.c", "lua/asdf", "Lua/fzf_lib.lua", "file ",
    "file lua", "file with space", "lul lua", "lua", "src", "test",
    "So Danco Samba", "Danco", "not_file", "fasdzasdf", "asdf",
    "previewers/utils.lua", "previewers/buffer.lua", "previewers/term.lua",
    "lua/random_previewer", "   leading", "trailing   ", "", " ",
    // Multi byte, to cover the UTF-8 and Unicode table code.
    "So Danço Samba", "Danço", "Dança", "ÄÖÜ.lua", "äöü.lua", "src/日本語.lua",
    "naïve/café.txt", "aéb", "𝔘𝔫𝔦𝔠𝔬𝔡𝔢",
    // Malformed: a byte that can never lead, and a
    // two byte lead with nothing following it.
    "\xff\xc3", NULL};

static const char *patterns[] = {
    "fzf",        "src",  "lua",         "!fzf",     "!fzf !test",
    "file\\ lua", "\\ ",  "'src | ^Lua", ".lua$",    ".lua$ 'previewer !'term",
    "src | src",  "^lua", "^lua$",       "fzf !lib", "So",
    "danco",      "f",    "danço",       "Danço",    "ç",
    "äöü",        "ÄÖÜ",  "日本",        "naive",    "'café",
    "^ä",         "𝔘𝔫",   ".lua$ ç",     NULL};

static void dump(void) {
  fzf_slab_t *slab = fzf_make_default_slab();
  for (int norm = 0; norm < 2; norm++) {
    for (size_t pi = 0; patterns[pi]; pi++) {
      char buf[64];
      snprintf(buf, sizeof(buf), "%s", patterns[pi]);
      fzf_pattern_t *p = fzf_parse_pattern(CaseSmart, norm, buf, true);
      for (size_t ci = 0; corpus[ci]; ci++) {
        printf("norm=%d %-26s %-36s score=%d pos=", norm, patterns[pi],
               corpus[ci], fzf_get_score(corpus[ci], p, slab));
        fzf_position_t *pos = fzf_get_positions(corpus[ci], p, slab);
        if (!pos) {
          printf("nil");
        } else {
          printf("[");
          for (size_t i = 0; i < pos->size; i++) {
            printf("%s%u", i ? "," : "", pos->data[i]);
          }
          printf("]");
          fzf_free_positions(pos);
        }
        printf("\n");
      }
      fzf_free_pattern(p);
    }
  }

  // Each algorithm directly, including ones parse_pattern does not route to.
  const char *algnames[] = {"v1", "v2", "exact", "prefix", "suffix", "equal"};
  fzf_result_t (*algs[])(bool, bool, fzf_string_t *, fzf_string_t *,
                         fzf_position_t *, fzf_slab_t *) = {
      fzf_fuzzy_match_v1, fzf_fuzzy_match_v2, fzf_exact_match_naive,
      fzf_prefix_match,   fzf_suffix_match,   fzf_equal_match};
  for (size_t a = 0; a < 6; a++) {
    for (size_t ci = 0; corpus[ci]; ci++) {
      for (size_t pi = 0; patterns[pi]; pi++) {
        for (int cs = 0; cs < 2; cs++) {
          for (int norm = 0; norm < 2; norm++) {
            fzf_string_t t = fzf_string_init(corpus[ci]);
            fzf_string_t p = fzf_string_init(patterns[pi]);
            fzf_position_t *pos = fzf_pos_array(0);
            fzf_result_t res = algs[a](cs, norm, &t, &p, pos, slab);
            printf("%-6s cs=%d norm=%d %-26s %-36s %d %d %d [", algnames[a], cs,
                   norm, patterns[pi], corpus[ci], res.start, res.end,
                   res.score);
            for (size_t i = 0; i < pos->size; i++) {
              printf("%s%u", i ? "," : "", pos->data[i]);
            }
            printf("]\n");
            fzf_free_positions(pos);
          }
        }
      }
    }
  }
  fzf_free_slab(slab);
}

int main(int argc, char **argv) {
  if (argc > 1 && strcmp(argv[1], "--dump") == 0) {
    dump();
    return 0;
  }

  test_crash_regressions();
  test_utf8();
  test_utf8_pattern();
  test_simd();
  fuzz(argc > 1 ? atoi(argv[1]) : 20000);

  printf("%d checks, %d failures\n", checks, failures);
  return failures ? 1 : 0;
}
