// The six matching algorithms and the scoring they share, ported from fzf's
// algo.go. Offsets returned in fzf_result_t and fzf_position_t are byte
// offsets, because telescope passes them to nvim_buf_add_highlight(), which
// takes byte columns. Code point indices stay internal to this file.

#include "fzf.h"
#include "fzf_internal.h"
#include "fzf_pos.h"
#include "fzf_simd.h"
#include "fzf_slab.h"
#include "fzf_unicode.h"
#include "fzf_utf8.h"

#include <string.h>

// ASCII only. isspace() depends on the locale for bytes >= 0x80 and could
// split a UTF-8 sequence. Unlike fzf, this does not trim Unicode whitespace.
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

// `idx` is a byte offset and must sit on a code point boundary.
static int16_t bonus_at(fzf_string_t *input, size_t idx) {
  if (idx == 0) {
    return BonusBoundary;
  }
  return bonus_for(char_class_of(rune_at(input, prev_rune_start(input, idx))),
                   char_class_of(rune_at(input, idx)));
}

// The other byte that folds to `b`, or `b` itself.
static unsigned char upper_if_folded(bool case_sensitive, char b) {
  return !case_sensitive && b >= 'a' && b <= 'z' ? (unsigned char)(b - 32)
                                                 : (unsigned char)b;
}

/* Byte offset of the first (try_skip) or last (try_skip_back) character in
 * `input` at or after `from` that matches `b`, or -1. Only called when text
 * and pattern are both ASCII.
 */
static int32_t try_skip(fzf_string_t *input, bool case_sensitive, char b,
                        int32_t from) {
  return fzf_find2(input->data, input->len, (size_t)from, (unsigned char)b,
                   upper_if_folded(case_sensitive, b));
}

static int32_t try_skip_back(fzf_string_t *input, bool case_sensitive, char b,
                             int32_t from) {
  return fzf_rfind2(input->data, input->len, (size_t)from, (unsigned char)b,
                    upper_if_folded(case_sensitive, b));
}

/* Byte level prefilter, like fzf's asciiFuzzyIndex. Returns a lower bound on
 * where a match can start, or -1 when no match is possible. Non ASCII text
 * cannot be byte scanned and always gets 0. Otherwise, if `f` is not NULL,
 * f[i] is the first occurrence of the pattern's character i after f[i - 1].
 *
 * Callers use the result as a code point index. That works because it is
 * either 0 or the text is ASCII, where code point index and byte offset agree.
 */
static int32_t ascii_fuzzy_index(fzf_string_t *input, fzf_string_t *pattern,
                                 bool case_sensitive, int32_t *f) {
  if (!input->ascii) {
    return 0;
  }
  if (!pattern->ascii) {
    return -1;
  }

  int32_t first_idx = 0;
  int32_t idx = 0;
  for (size_t pidx = 0; pidx < pattern->len; pidx++) {
    char b = pattern->data[pidx];
    // Folded ASCII text has no capitals.
    if (!case_sensitive && b >= 'A' && b <= 'Z') {
      return -1;
    }
    idx = try_skip(input, case_sensitive, b, idx);
    if (idx < 0) {
      return -1;
    }
    if (pidx == 0 && idx > 0) {
      first_idx = idx - 1;
    }
    if (f != NULL) {
      f[pidx] = idx;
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
    // After the whole pattern has matched, `p` is -1 and the remaining
    // characters only add gap penalties.
    size_t pnext = pidx;
    int32_t p = pidx < pattern->len ? next_rune(pattern, &pnext) : -1;
    if (c == p) {
      // Report every byte of the code point so the highlight covers the whole
      // glyph.
      insert_range(pos, cstart, idx);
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
  if (ascii_fuzzy_index(text, pattern, case_sensitive, NULL) < 0) {
    return (fzf_result_t){-1, -1, 0};
  }

  // Forward scan for the earliest match end. All offsets are bytes.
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
    // Backward scan to tighten the start.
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

/* Fills one row of fuzzy_match_v2's score matrix `h` and run lengths `c`
 * from column `col` to `width - 1`. The row above sits `width` cells before
 * `h` and `c`. Column 0 is the first match of the pattern's first character.
 * Each match of `pchar` is scored on its own, and the cells between matches
 * are filled in blocks. Returns the first column with the row's best score,
 * and that score in `*best`.
 */
static size_t score_row(const int32_t *t, const int16_t *bo, int16_t *h,
                        int16_t *c, size_t width, size_t col, bool first_row,
                        int32_t pchar, int16_t *best) {
  const int16_t *hu = first_row ? NULL : h - width;
  const int16_t *cu = first_row ? NULL : c - width;
  int16_t prev = 0; // score of the cell to the left
  bool in_gap = false;
  int16_t best_score = 0;
  size_t best_col = 0;
  for (;;) {
    int32_t first = prev + (in_gap ? ScoreGapExtention : ScoreGapStart);
    size_t m =
        col + fzf_gap_run(t + col, h + col, c + col, width - col, pchar, first);
    if (m > col) {
      prev = h[m - 1];
      in_gap = prev > 0;
    }
    if (m == width) {
      break;
    }
    int16_t score;
    if (first_row) {
      score = ScoreMatch + bo[m] * BonusFirstCharMultiplier;
      c[m] = 1;
      in_gap = false;
    } else {
      int16_t s1 = hu[m - 1] + ScoreMatch;
      int16_t s2 = prev + (in_gap ? ScoreGapExtention : ScoreGapStart);
      int16_t b = bo[m];
      int16_t consecutive = cu[m - 1] + 1;
      if (b == BonusBoundary) {
        consecutive = 1;
      } else if (consecutive > 1) {
        b = max16(b,
                  max16(BonusConsecutive, bo[m - ((size_t)consecutive) + 1]));
      }
      if (s1 + b < s2) {
        s1 += bo[m];
        consecutive = 0;
      } else {
        s1 += b;
      }
      c[m] = consecutive;
      in_gap = s1 < s2;
      score = max16(max16(s1, s2), 0);
    }
    // Gap cells score less than the match before them, so the best cell is
    // a match.
    if (score > best_score) {
      best_score = score;
      best_col = m;
    }
    h[m] = score;
    prev = score;
    col = m + 1;
  }
  *best = best_score;
  return best_col;
}

fzf_result_t fzf_fuzzy_match_v2(bool case_sensitive, bool normalize,
                                fzf_string_t *text, fzf_string_t *pattern,
                                fzf_position_t *pos, fzf_slab_t *slab) {
  // All indices here are code point indices. `rb` maps them back to byte
  // offsets for the result.
  const size_t M = pattern->ulen;
  const size_t N = text->ulen;
  if (M == 0) {
    return (fzf_result_t){0, 0, 0};
  }
  if (slab != NULL && N * M > slab->I16.cap) {
    return fzf_fuzzy_match_v1(case_sensitive, normalize, text, pattern, pos,
                              slab);
  }

  size_t offset16 = 0;
  size_t offset32 = 0;

  // The first occurrence of each character in the pattern
  fzf_i32_t f = alloc32(&offset32, slab, M);

  // A match lies within T[idx, end). For ASCII text, `end` is just past the
  // last occurrence of the pattern's last character.
  size_t idx;
  size_t end = N;
  {
    int32_t tmp_idx = ascii_fuzzy_index(text, pattern, case_sensitive, f.data);
    if (tmp_idx < 0) {
      free_alloc(f);
      return (fzf_result_t){-1, -1, 0};
    }
    idx = (size_t)tmp_idx;
    if (text->ascii) {
      end = (size_t)try_skip_back(text, case_sensitive,
                                  pattern->data[pattern->len - 1], tmp_idx) +
            1;
    }
  }

  // Bonus point for each positions
  fzf_i16_t bo = alloc16(&offset16, slab, end);
  // Rune array, padded for fzf_gap_run()
  fzf_i32_t t = alloc32(&offset32, slab, end + FZF_GAP_PAD);
  // Maps code point index to byte offset. Only allocated when the two differ.
  bool needs_map = text->len != text->ulen;
  fzf_i32_t rb = needs_map ? alloc32(&offset32, slab, N + 1)
                           : (fzf_i32_t){NULL, 0, 0, false};
  if (!text->ascii) {
    decode_into(text, &t, needs_map ? &rb : NULL);
  }
  // Pattern code points for the DP. An ASCII pattern is read byte by byte
  // instead, which saves an allocation per candidate line.
  bool decode_pat = !pattern->ascii;
  fzf_i32_t p =
      decode_pat ? alloc32(&offset32, slab, M) : (fzf_i32_t){NULL, 0, 0, false};
  if (decode_pat) {
    decode_into(pattern, &p, NULL);
  }

#define RUNE_TO_BYTE(i) (needs_map ? (size_t)rb.data[i] : (size_t)(i))
#define PAT_RUNE(i)                                                            \
  (decode_pat ? p.data[i] : (int32_t)(unsigned char)pattern->data[i])
#define FREE_PHASE2                                                            \
  if (decode_pat) {                                                            \
    free_alloc(p);                                                             \
  }                                                                            \
  if (needs_map) {                                                             \
    free_alloc(rb);                                                            \
  }                                                                            \
  free_alloc(t);                                                               \
  free_alloc(f);                                                               \
  free_alloc(bo)

  // Phase 1. Fold T[idx, end) and compute the bonus of each position. ASCII
  // text was not decoded into `t`, so this fills it from the bytes.
  {
    const char *src = text->data;
    char_class prev_class = CharNonWord;
    size_t i = idx;
    if (text->ascii) {
      // The last chunk ends at `end` and may overlap the one before it.
      while (i < end && end >= FZF_SIMD_W) {
        size_t at = min64u(i, end - FZF_SIMD_W);
        if (at < i) {
          prev_class = at > 0 ? char_class_of_ascii((unsigned char)src[at - 1])
                              : CharNonWord;
        }
        if (!fzf_phase1_chunk(src + at, t.data + at, bo.data + at, &prev_class,
                              case_sensitive)) {
          break;
        }
        i = at + FZF_SIMD_W;
      }
      for (size_t k = i; k < end; k++) {
        t.data[k] = (unsigned char)src[k];
      }
    }
    for (; i < end; i++) {
      int32_t ch = t.data[i];
      char_class class = char_class_of(ch);
      t.data[i] = fold_classified_rune(ch, class, case_sensitive, normalize);
      bo.data[i] = bonus_for(prev_class, class);
      prev_class = class;
    }
  }

  // Phase 2. The first occurrence of each pattern character, in order, and
  // the last occurrence of the last one, where every match ends. The
  // prefilter found both in ASCII text.
  size_t last_idx = end - 1;
  if (!text->ascii) {
    size_t i = idx;
    for (size_t pidx = 0; pidx < M; pidx++) {
      i += fzf_find_i32(t.data + i, end - i, PAT_RUNE(pidx));
      if (i == end) {
        FREE_PHASE2;
        return (fzf_result_t){-1, -1, 0};
      }
      f.data[pidx] = (int32_t)i;
      i++;
    }
    int32_t plast = PAT_RUNE(M - 1);
    while (t.data[last_idx] != plast) {
      last_idx--;
    }
  }

  int16_t max_score = 0;
  size_t max_score_pos = 0;
  size_t f0 = (size_t)f.data[0];

  if (M == 1) {
    // The first occurrence with the highest bonus wins.
    int32_t pchar0 = PAT_RUNE(0);
    for (size_t i = f0; i <= last_idx;) {
      int16_t bonus = bo.data[i];
      int16_t score = ScoreMatch + bonus * BonusFirstCharMultiplier;
      if (score > max_score) {
        max_score = score;
        max_score_pos = i;
        if (bonus == BonusBoundary) {
          break;
        }
      }
      i++;
      i += fzf_find_i32(t.data + i, last_idx + 1 - i, pchar0);
    }
    size_t start = RUNE_TO_BYTE(max_score_pos);
    size_t stop = RUNE_TO_BYTE(max_score_pos + 1);
    FREE_PHASE2;
    insert_range(pos, start, stop);
    return (fzf_result_t){(int32_t)start, (int32_t)stop, max_score};
  }

  // Phase 3. Fill the score matrix `h` and the run lengths `c`. Columns
  // start at f0, and row `r` is filled from f[r] to last_idx.
  size_t width = last_idx - f0 + 1;
  fzf_i16_t h = alloc16(&offset16, slab, width * M + FZF_GAP_PAD);
  fzf_i16_t c = alloc16(&offset16, slab, width * M + FZF_GAP_PAD);
  for (size_t i = end; i < end + FZF_GAP_PAD; i++) {
    t.data[i] = -1;
  }
  for (size_t row = 0; row < M; row++) {
    max_score_pos =
        f0 + score_row(t.data + f0, bo.data + f0, &h.data[row * width],
                       &c.data[row * width], width, (size_t)f.data[row] - f0,
                       row == 0, PAT_RUNE(row), &max_score);
  }

  resize_pos(pos, M, M);
  size_t j = f0;
  {
    // Walk the DP table back from the best cell to the start of the match.
    // This also runs when `pos` is NULL, because `j` is the result's start.
    size_t i = M - 1;
    size_t j0 = max_score_pos - f0; // column, counted from f0
    const int16_t *hr = &h.data[i * width];
    const int16_t *cr = &c.data[i * width];
    bool prefer_match = true;
    for (;;) {
      size_t fi = (size_t)f.data[i] - f0;
      int16_t s = hr[j0];
      int16_t s1 = i > 0 && j0 >= fi ? (hr - width)[j0 - 1] : 0;
      int16_t s2 = j0 > fi ? hr[j0 - 1] : 0;
      bool matched = s > s1 && (s > s2 || (s == s2 && prefer_match));
      if (matched) {
        // Report every byte of the matched code point so the highlight covers
        // the whole glyph.
        if (needs_map) {
          insert_range(pos, RUNE_TO_BYTE(f0 + j0), RUNE_TO_BYTE(f0 + j0 + 1));
        } else {
          // This loop also runs for fzf_get_score, which passes pos == NULL.
          append_pos(pos, f0 + j0);
        }
        if (i == 0) {
          j = f0 + j0;
          break;
        }
      }
      // The row below was only filled from column f[i + 1] on.
      prefer_match =
          cr[j0] > 1 || (i + 1 < M && f0 + j0 + 1 >= (size_t)f.data[i + 1] &&
                         (cr + width)[j0 + 1] > 0);
      if (matched) {
        i--;
        hr -= width;
        cr -= width;
      }
      if (j0 == 0) {
        // Stop at the first column, or `j0--` wraps and indexes `h` out of
        // bounds.
        break;
      }
      j0--;
      // A cell whose character is not p[i] cannot match, so skip left to the
      // previous p[i].
      int32_t pchar = PAT_RUNE(i);
      if (t.data[f0 + j0] != pchar) {
        while (t.data[f0 + j0] != pchar) {
          j0--;
        }
        prefer_match = i + 1 < M && f0 + j0 + 2 >= (size_t)f.data[i + 1] &&
                       (cr + width)[j0 + 2] > 0;
      }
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

/* Exact match on ASCII text and pattern, where code points are bytes and
 * folding only lowercases A-Z. Jumps between occurrences of the first pattern
 * byte. Returns the best bonus and writes its offset to `*start`, or returns -1
 * when nothing matches. Like the generic loop, the leftmost of equal bonuses
 * wins and a boundary match ends the search. */
static int16_t ascii_exact_index(fzf_string_t *text, fzf_string_t *pattern,
                                 bool case_sensitive, size_t *start) {
  const unsigned char *t = (const unsigned char *)text->data;
  const unsigned char *p = (const unsigned char *)pattern->data;
  const size_t m = pattern->len;
  // Candidate starts are [0, n).
  const size_t n = text->len - m + 1;
  unsigned char b = p[0];
  unsigned char b2 = upper_if_folded(case_sensitive, (char)b);
  int16_t best_bonus = -1;
  size_t s = 0;
  while (s < n) {
    int32_t i = fzf_find2((const char *)t, n, s, b, b2);
    if (i < 0) {
      break;
    }
    s = (size_t)i;
    size_t k = 0;
    while (k < m) {
      unsigned char c = t[s + k];
      if (!case_sensitive && c >= 'A' && c <= 'Z') {
        c += 32;
      }
      if (c != p[k]) {
        break;
      }
      k++;
    }
    if (k == m) {
      int16_t bonus = bonus_at(text, s);
      if (bonus > best_bonus) {
        *start = s;
        best_bonus = bonus;
      }
      if (bonus == BonusBoundary) {
        break;
      }
    }
    s++;
  }
  return best_bonus;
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

  size_t best_start = 0, best_end = 0;
  int16_t best_bonus = -1;
  if (text->ascii) {
    // A non ASCII pattern cannot match ASCII text.
    if (pattern->ascii) {
      best_bonus =
          ascii_exact_index(text, pattern, case_sensitive, &best_start);
      best_end = best_start + pattern->len;
    }
  } else {
    // All offsets are bytes. `cand` is where the current candidate match
    // started.
    size_t idx = 0, pidx = 0, cand = 0;
    int16_t bonus = 0;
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
  // Use the byte cursor. With normalization or case folding, the text can
  // encode the matched characters with a different byte width than the pattern.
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
  if (trimmed_ulen < pattern->ulen) {
    return (fzf_result_t){-1, -1, 0};
  }
  // Walk back over the last pattern->ulen code points to find the byte offset
  // where the comparison starts. In ASCII text each one is a byte.
  size_t start = trimmed_len;
  if (text->ascii) {
    start -= pattern->ulen;
  } else {
    for (size_t k = 0; k < pattern->ulen; k++) {
      start = prev_rune_start(text, start);
    }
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
