#ifndef FZF_SLAB_H_
#define FZF_SLAB_H_

#include "fzf.h"
#include "fzf_internal.h"

#include <string.h>

/* Scratch allocation out of the caller's slab. fzf_fuzzy_match_v2() calls
 * these several times per candidate line, so they live in the header to stay
 * inline. */

/* Hand out `size` entries from the slab when it has room, otherwise malloc.
 * `*offset` is the caller's running cursor into the slab. The `allocated` flag
 * on the result tells free_alloc() which of the two happened. */
static inline fzf_i16_t alloc16(size_t *offset, fzf_slab_t *slab, size_t size) {
  if (slab != NULL && slab->I16.cap > *offset + size) {
    int16_t *data = slab->I16.data + *offset;
    *offset += size;
    return (fzf_i16_t){
        .data = data, .size = size, .cap = size, .allocated = false};
  }
  int16_t *data = (int16_t *)malloc(size * sizeof(int16_t));
  memset(data, 0, size * sizeof(int16_t));
  return (fzf_i16_t){
      .data = data, .size = size, .cap = size, .allocated = true};
}

static inline fzf_i32_t alloc32(size_t *offset, fzf_slab_t *slab, size_t size) {
  if (slab != NULL && slab->I32.cap > *offset + size) {
    int32_t *data = slab->I32.data + *offset;
    *offset += size;
    return (fzf_i32_t){
        .data = data, .size = size, .cap = size, .allocated = false};
  }
  int32_t *data = (int32_t *)malloc(size * sizeof(int32_t));
  memset(data, 0, size * sizeof(int32_t));
  return (fzf_i32_t){
      .data = data, .size = size, .cap = size, .allocated = true};
}

#endif // FZF_SLAB_H_
