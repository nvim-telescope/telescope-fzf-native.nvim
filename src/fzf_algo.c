// The six matching algorithms and the scoring they share, ported from fzf's
// algo.go. Offsets returned in fzf_result_t and fzf_position_t are byte
// offsets, because telescope passes them to nvim_buf_add_highlight(), which
// takes byte columns. Code point indices stay internal to this file.

#include "fzf.h"
#include "fzf_internal.h"
#include "fzf_pos.h"
#include "fzf_slab.h"
#include "fzf_unicode.h"
#include "fzf_utf8.h"

#include <string.h>

static int32_t index_byte(fzf_string_t *string, char b) {
  for (size_t i = 0; i < string->len; i++) {
    if (string->data[i] == b) {
      return (int32_t)i;
    }
  }
  return -1;
}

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

/* Byte level prefilter, like fzf's asciiFuzzyIndex. Returns a lower bound on
 * where a match can start, or -1 when no match is possible. Non ASCII text
 * cannot be byte scanned and always gets 0.
 *
 * Callers use the result as a code point index. That works because it is
 * either 0 or the text is ASCII, where code point index and byte offset agree.
 */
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
  if (ascii_fuzzy_index(text, pattern, case_sensitive) < 0) {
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
  // Maps code point index to byte offset. Only allocated when the two differ.
  bool needs_map = text->len != text->ulen;
  fzf_i32_t rb = needs_map ? alloc32(&offset32, slab, N + 1)
                           : (fzf_i32_t){NULL, 0, 0, false};
  decode_into(text, &t, needs_map ? &rb : NULL);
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

  // Phase 2. Calculate bonus for each point
  int16_t max_score = 0;
  size_t max_score_pos = 0;

  size_t pidx = 0;
  size_t last_idx = 0;

  int32_t pchar0 = PAT_RUNE(0);
  int32_t pchar = pchar0;
  int16_t prev_h0 = 0;
  char_class prev_class = CharNonWord;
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
    // Walk the DP table back from the best cell to the start of the match.
    // This also runs when `pos` is NULL, because `j` is the result's start.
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
        // Report every byte of the matched code point so the highlight covers
        // the whole glyph.
        if (needs_map) {
          insert_range(pos, RUNE_TO_BYTE(jj), RUNE_TO_BYTE(jj + 1));
        } else {
          // This loop also runs for fzf_get_score, which passes pos == NULL.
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
        // Stop at the first column, or `jj--` wraps and indexes `h` out of
        // bounds.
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

  // All offsets are bytes. `cand` is where the current candidate match started.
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
  // where the comparison starts.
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
