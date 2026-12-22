#pragma once
#include "jit_debug_wire.h"

#include <stdbool.h>
#include <stddef.h>
#include <string.h>

/* This is still a native, same-host packet, not an on-disk format. Pin its
 * layout so changing a struct cannot silently change the live protocol. */
_Static_assert(sizeof(AirdbJitRow) == 8, "airdb row layout");
_Static_assert(offsetof(AirdbJitMap, base) == 8, "airdb base layout");
_Static_assert(offsetof(AirdbJitMap, source) == 24, "airdb source layout");
_Static_assert(offsetof(AirdbJitMap, rows) == 24 + AIRDB_JIT_SOURCE_CAP + AIRDB_JIT_NAME_CAP,
               "airdb rows layout");
_Static_assert(sizeof(AirdbJitMap) == 24 + AIRDB_JIT_SOURCE_CAP + AIRDB_JIT_NAME_CAP +
               8 * AIRDB_JIT_ROW_CAP, "airdb packet layout");

/* The producer must check before narrowing the size or copying any rows.
 * The receiver passes its exact-size packet through the same bounds rules. */
static inline bool airdb_jit_range(uint64_t base, uint64_t size, unsigned count) {
  return base && size && size <= AIRDB_JIT_CODE_CAP && base <= UINT64_MAX - size &&
         count && count <= AIRDB_JIT_ROW_CAP;
}

static inline bool airdb_jit_map_valid(const AirdbJitMap *m) {
  if (m->magic != AIRDB_JIT_WIRE_MAGIC || m->reserved ||
      !airdb_jit_range(m->base,m->size,m->count) ||
      !m->source[0] || !memchr(m->source,0,sizeof m->source) ||
      !m->name[0] || !memchr(m->name,0,sizeof m->name)) return false;
  for (unsigned i = 0; i < m->count; ++i)
    if (!m->rows[i].line || m->rows[i].offset >= m->size ||
        (i && m->rows[i].offset <= m->rows[i-1].offset)) return false;
  return true;
}

/* Queries require an admitted map. Multiple machine-code ranges can share
 * one source line; a breakpoint must use the first exact emitted row. */
static inline bool airdb_exact_line(const AirdbJitMap *m, uint32_t line, uint64_t *pc) {
  for (unsigned i = 0; i < m->count; ++i)
    if (m->rows[i].line == line) {
      *pc = m->base + m->rows[i].offset;
      return true;
    }
  return false;
}

/* Source stepping follows the most recent row at or before the PC, but
 * never covers the leading unmapped prefix or the function's end. This is
 * intentionally not the archived HCRT nearest-with-earlier-tie policy. */
static inline uint32_t airdb_pc_line(const AirdbJitMap *m, uint64_t pc) {
  if (pc < m->base || pc - m->base >= m->size) return 0;
  uint64_t off = pc - m->base;
  unsigned lo = 0, hi = m->count;
  while (lo < hi) {
    unsigned mid = lo + (hi - lo) / 2;
    if (m->rows[mid].offset <= off) lo = mid + 1;
    else hi = mid;
  }
  return lo ? m->rows[lo-1].line : 0;
}

static inline bool airdb_ident(const char *s, size_t cap) {
  for (size_t i = 0; i < cap; ++i) {
    unsigned char c = (unsigned char)s[i];
    if (!c) return i != 0;
    if ((c<'A' || c>'Z') && (c<'a' || c>'z') && c!='_' &&
        (!i || c<'0' || c>'9')) return false;
  }
  return false;
}

static inline bool airdb_jit_local_valid(const AirdbJitLocalMap *m) {
  if (!m->live_word || (m->live_word & 7) || m->live_word > UINT64_MAX - 7 ||
      m->magic != AIRDB_JIT_LOCAL_MAGIC || !airdb_jit_range(m->base,m->size,1) ||
      m->lo >= m->hi || m->hi > m->size ||
      m->x64_reg < -1 || m->x64_reg > 15 || !m->count ||
      m->count > AIRDB_JIT_FIELD_CAP || !m->bytes || m->bytes > AIRDB_JIT_RECORD_CAP ||
      !airdb_ident(m->name,sizeof m->name) || !airdb_ident(m->record,sizeof m->record))
    return false;
  for (unsigned i=0; i<m->count; ++i) {
    const AirdbJitField *f=&m->fields[i];
    if (!airdb_ident(f->name,sizeof f->name) || f->raw < 1 || f->raw > 8) return false;
    unsigned w=1u<<((f->raw-1)/2);
    if (w>m->bytes || f->offset>m->bytes-w) return false;
    for (unsigned j=0; j<i; ++j) {
      const AirdbJitField *g=&m->fields[j];
      unsigned v=1u<<((g->raw-1)/2);
      if (!strcmp(f->name,g->name) || (g->offset<f->offset+w && f->offset<g->offset+v))
        return false;
    }
  }
  return true;
}
