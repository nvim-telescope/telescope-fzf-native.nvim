#ifndef FZF_POS_H_
#define FZF_POS_H_

#include "fzf.h"

#include <stdlib.h>

/* The growable array of matched byte offsets handed back to the caller.
 * These helpers run once per matched character, so they live in the header to
 * stay inline. */

/* Reserve room for `comp` more entries. `add_len` is the capacity to start
 * from while the array is still empty. */
static inline void resize_pos(fzf_position_t *pos, size_t add_len,
                              size_t comp) {
  if (!pos || pos->size + comp <= pos->cap) {
    return;
  }
  // Grow geometrically. A multi byte match appends one position per byte.
  size_t want = pos->size + comp;
  size_t grown = pos->cap ? pos->cap * 2 : (add_len > 0 ? add_len : 1);
  pos->cap = grown > want ? grown : want;
  pos->data = (uint32_t *)realloc(pos->data, sizeof(uint32_t) * pos->cap);
}

/* Skips the NULL check. Only call it when `pos` is known to be non NULL. */
static inline void unsafe_append_pos(fzf_position_t *pos, size_t value) {
  resize_pos(pos, pos->cap, 1);
  pos->data[pos->size] = value;
  pos->size++;
}

/* For paths shared with fzf_get_score(), which passes pos == NULL. */
static inline void append_pos(fzf_position_t *pos, size_t value) {
  if (pos) {
    unsafe_append_pos(pos, value);
  }
}

/* Append every index in [start, end). Positions are byte offsets, so this
 * highlights all bytes of a matched multi byte code point. */
static inline void insert_range(fzf_position_t *pos, size_t start, size_t end) {
  if (!pos || end <= start) {
    return;
  }

  resize_pos(pos, end - start, end - start);
  for (size_t k = start; k < end; k++) {
    pos->data[pos->size] = k;
    pos->size++;
  }
}

#endif // FZF_POS_H_
