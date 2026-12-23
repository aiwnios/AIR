/* The legacy TempleOS archive algorithm, adapted from Src/Compress.HC and
 * tests/check_dbg_info.py, with explicit input, dictionary and output bounds.
 * This is independent of the guest heap, JIT, loader, and legacy writer. */
#include "hcrt_archive.h"

#include <stdlib.h>
#include <string.h>

enum { ARC_HEADER = 17, ARC_BITS = 12, ARC_MAX = 1 << ARC_BITS,
       ARC_MAX_EXPANDED = 16 * 1024 * 1024, CT_NONE = 1, CT_7 = 2, CT_8 = 3 };

typedef struct {
  const uint8_t *raw;
  size_t bits, pos;
  unsigned literal, old, pending, free_idx, bits_per_code, limit;
  int next[ARC_MAX], head[ARC_MAX];
  uint16_t parent[ARC_MAX];
  uint8_t byte[ARC_MAX], occupied[ARC_MAX], stack[ARC_MAX + 1];
} Archive;

static uint64_t le64(const uint8_t *p) {
  uint64_t n = 0;
  for (unsigned i = 0; i < 8; ++i) n |= (uint64_t)p[i] << (8 * i);
  return n;
}
static int get_code(Archive *a, unsigned *out) {
  unsigned width = a->bits_per_code;
  if (width > a->bits - a->pos) return 0;
  unsigned partial = (unsigned)a->pos & 7u;
  const uint8_t *p = a->raw + a->pos / 8;
  unsigned n = p[0];
  if (partial + width > 8) n |= (unsigned)p[1] << 8;
  if (partial + width > 16) n |= (unsigned)p[2] << 16;
  *out = (n >> partial) & ((1u << width) - 1);
  a->pos += width;
  return 1;
}
/* ArcEntryGet grows the width ahead of use and eventually reuses dictionary
 * leaves. The entry scheduled for reuse is removed from its old prefix chain. */
static int next_entry(Archive *a) {
  a->old = a->pending;
  unsigned i = a->free_idx;
  if (a->bits_per_code < ARC_BITS) {
    a->pending = i;
    if (++i == a->limit) {
      ++a->bits_per_code;
      a->limit <<= 1;
    }
  } else {
    unsigned room = a->limit - a->literal;
    do {
      if (!room--) return 0;
      if (++i == a->limit) i = a->literal;
    } while (a->head[i] != -1);
    if (a->occupied[i]) {
      int *link = &a->head[a->parent[i]];
      for (unsigned n = 0; *link != (int)i; ++n) {
        if (*link < 0 || *link >= ARC_MAX || n >= ARC_MAX) return 0;
        link = &a->next[*link];
      }
      *link = a->next[i];
      a->occupied[i] = 0;
    }
    a->pending = i;
  }
  a->free_idx = i;
  if (a->pending >= ARC_MAX) return 0;
  return 1;
}
static int expand_codes(const uint8_t *raw, size_t n, unsigned ctype, uint8_t *out, size_t length) {
  Archive a = {.raw=raw,.bits=n*8,.pos=ARC_HEADER*8};
  unsigned width = ctype == CT_7 ? 7 : 8;
  a.literal = a.free_idx = 1u << width;
  a.bits_per_code = width + 1;
  a.limit = 1u << a.bits_per_code;
  for (unsigned i = 0; i < ARC_MAX; ++i) a.head[i] = a.next[i] = -1;
  unsigned last;
  if (!next_entry(&a) || !get_code(&a, &last) || last >= a.literal || !next_entry(&a)) return 0;
  out[0] = (uint8_t)last;
  size_t at = 1;
  unsigned ch = last;
  while (at < length) {
    unsigned code;
    if (!get_code(&a, &code)) return 0;
    unsigned pos = code;
    size_t count = 0;
    if (code == a.old) {
      a.stack[count++] = (uint8_t)ch;
      pos = last;
    }
    while (pos >= a.literal) {
      if (pos >= ARC_MAX || !a.occupied[pos] || count >= ARC_MAX) return 0;
      a.stack[count++] = a.byte[pos];
      pos = a.parent[pos];
    }
    a.stack[count++] = (uint8_t)pos;
    if (count > length - at || a.old >= ARC_MAX || a.occupied[a.old]) return 0;
    ch = pos;
    a.parent[a.old] = (uint16_t)last;
    a.byte[a.old] = (uint8_t)ch;
    a.next[a.old] = a.head[last];
    a.head[last] = (int)a.old;
    a.occupied[a.old] = 1;
    if (!next_entry(&a)) return 0;
    while (count) out[at++] = a.stack[--count];
    last = code;
  }
  return 1;
}

int hcrt_expand(const uint8_t *raw, size_t size, uint8_t **out, size_t *expanded) {
  *out = NULL;
  *expanded = 0;
  if (size < ARC_HEADER || size > ARC_MAX_EXPANDED + ARC_HEADER || le64(raw) != size) return 0;
  uint64_t length = le64(raw + 8);
  unsigned type = raw[16];
  if (!length || length > ARC_MAX_EXPANDED || type < CT_NONE || type > CT_8) return 0;
  if (type == CT_NONE && size - ARC_HEADER != length) return 0;
  uint8_t *data = malloc((size_t)length);
  if (!data) return 0;
  if (type == CT_NONE) memcpy(data, raw + ARC_HEADER, (size_t)length);
  else if (!expand_codes(raw, size, type, data, (size_t)length)) { free(data); return 0; }
  *out = data;
  *expanded = (size_t)length;
  return 1;
}
