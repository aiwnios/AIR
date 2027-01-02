/* 32-byte compact SSA value row candidate (`AirValue32`) + flat side tables.
 *
 * Layout:
 *   - 32-byte hot row: u16 op, mode, flags, form; u32 type, a, b, c;
 *     union { uint64_t imm; struct { uint32_t x, y; }; }.
 *   - Indexed store uses a/b/c for base/index/data, x for signed displacement
 *     bits and y for the interned access descriptor. Form gives scale and
 *     index extension.
 *   - Common types and memory accesses are interned in dense tables.
 *   - Source locations, symbols, call spans, and uncommon effects live in
 *     sparse/flat side tables off the hot instruction stream.
 *
 * Supports lossless round-trip packing from/to `AirFunction` so benchmarks
 * can directly compare cache traffic and RSS against the 56-byte `AirValue`. */
#pragma once
#include "ir.h"
#include <stdlib.h>
#include <string.h>

typedef struct {
  uint16_t op, mode, flags, form;
  uint32_t type, a, b, c;
  union {
    uint64_t imm;
    struct { uint32_t x, y; };
  };
} AirValue32;
_Static_assert(sizeof(AirValue32) == 32, "AirValue32 candidate must be 32 bytes");

typedef struct {
  uint8_t base_type;  /* AirType */
  uint8_t vec_bytes;  /* 0=scalar/scalable, 16/32/64=fixed vector */
  uint16_t bits;      /* 1, 8, 16, 32, 64, 80, 128 */
  uint32_t lanes;     /* 1 for scalar, N for fixed vector, 0 for scalable */
} AirTypeIntern;

typedef struct {
  uint32_t val_id;
  int32_t line;
  uint32_t debug_location;
} AirSourceLocEntry;

typedef struct {
  uint32_t val_id;
  uint16_t symbol_kind;
  uint16_t reserved;
  uint32_t symbol_id;
  int32_t aux;
} AirSymbolSideEntry;

typedef struct {
  AirValue32 *v;
  uint32_t nv, vcap;
  AirBlock *block;
  uint32_t nb, bcap;
  uint32_t *edge_arg_off;
  uint32_t *edge_args;
  uint32_t nedges, nedge_args;
  AirTypeIntern *types;
  uint32_t ntypes, type_cap;
  AirMemAccess *accesses;
  uint32_t naccesses, access_cap;
  AirSourceLocEntry *locs;
  uint32_t nlocs, loc_cap;
  AirSymbolSideEntry *syms;
  uint32_t nsyms, sym_cap;
} AirSsaArena32;

static inline void air_arena32_free(AirSsaArena32 *a) {
  if (!a) return;
  free(a->v);
  free(a->block);
  free(a->edge_arg_off);
  free(a->edge_args);
  free(a->types);
  free(a->accesses);
  free(a->locs);
  free(a->syms);
  *a = (AirSsaArena32){0};
}

static inline uint32_t air_arena32_intern_type(AirSsaArena32 *a, AirType base, uint8_t vec_bytes) {
  AirTypeIntern key = {
    .base_type = (uint8_t)base,
    .vec_bytes = vec_bytes,
    .bits = (uint16_t)(base == AIR_F64 ? 64 : base == AIR_F32 ? 32 :
                       base == AIR_BOOL ? 1 : air_int_width(base)),
    .lanes = vec_bytes ? vec_bytes : 1u
  };
  for (uint32_t i = 0; i < a->ntypes; i++) {
    if (memcmp(&a->types[i], &key, sizeof key) == 0) return i;
  }
  if (a->ntypes >= a->type_cap) {
    uint32_t nc = a->type_cap ? a->type_cap * 2u : 16u;
    AirTypeIntern *p = (AirTypeIntern *)realloc(a->types, (size_t)nc * sizeof *p);
    if (!p) return 0;
    a->types = p;
    a->type_cap = nc;
  }
  a->types[a->ntypes] = key;
  return a->ntypes++;
}

static inline uint32_t air_arena32_intern_access(AirSsaArena32 *a, AirMemAccess desc) {
  for (uint32_t i = 1; i <= a->naccesses; i++) {
    if (memcmp(&a->accesses[i], &desc, sizeof desc) == 0) return i;
  }
  if (a->naccesses + 1u >= a->access_cap) {
    uint32_t nc = a->access_cap ? a->access_cap * 2u : 16u;
    AirMemAccess *p = (AirMemAccess *)realloc(a->accesses, (size_t)nc * sizeof *p);
    if (!p) return 0;
    if (!a->access_cap) memset(p, 0, sizeof *p);
    a->accesses = p;
    a->access_cap = nc;
  }
  a->accesses[++a->naccesses] = desc;
  return a->naccesses;
}

/* Pack an AirFunction into the 32-byte value row arena with flat side tables. */
static inline int air_arena32_pack(const AirFunction *f, AirSsaArena32 *a) {
  if (!f || !a) return 0;
  *a = (AirSsaArena32){0};
  if (f->nv) {
    a->v = (AirValue32 *)calloc(f->nv, sizeof *a->v);
    if (!a->v) goto fail;
    a->nv = a->vcap = f->nv;
  }
  if (f->nb) {
    a->block = (AirBlock *)malloc((size_t)f->nb * sizeof *a->block);
    if (!a->block) goto fail;
    memcpy(a->block, f->block, (size_t)f->nb * sizeof *a->block);
    a->nb = a->bcap = f->nb;
  }
  if (f->nedges && f->edge_arg_off) {
    a->edge_arg_off = (uint32_t *)malloc((size_t)(f->nedges + 1u) * sizeof(uint32_t));
    if (!a->edge_arg_off) goto fail;
    memcpy(a->edge_arg_off, f->edge_arg_off, (size_t)(f->nedges + 1u) * sizeof(uint32_t));
    a->nedges = f->nedges;
  }
  if (f->nedge_args && f->edge_args) {
    a->edge_args = (uint32_t *)malloc((size_t)f->nedge_args * sizeof(uint32_t));
    if (!a->edge_args) goto fail;
    memcpy(a->edge_args, f->edge_args, (size_t)f->nedge_args * sizeof(uint32_t));
    a->nedge_args = f->nedge_args;
  }
  for (uint32_t i = 0; i < f->nv; i++) {
    const AirValue *sv = &f->v[i];
    AirValue32 *dv = &a->v[i];
    dv->op = (uint16_t)sv->op;
    dv->mode = sv->mode ? sv->mode : (uint16_t)(sv->aux & 0xffffu);
    dv->flags = sv->flags;
    dv->form = sv->form;
    dv->type = air_arena32_intern_type(a, sv->type, sv->vec_bytes);
    dv->a = sv->a;
    dv->b = sv->b;
    dv->c = sv->c;
    if (sv->op == AIR_LOAD || sv->op == AIR_STORE) {
      AirMemAccess desc = {0};
      if (sv->access_id && f->accesses && sv->access_id <= f->naccesses) {
        desc = f->accesses[sv->access_id];
      } else {
        desc.width = (uint8_t)(sv->aux & 15u);
        desc.flags = (uint8_t)(((sv->aux & 16) ? AIR_ACCESS_SIGNED : 0u) |
                               ((sv->aux & 32) ? AIR_ACCESS_FLOAT : 0u) |
                               ((sv->aux & AIR_MEM_VOLATILE) ? AIR_ACCESS_VOLATILE : 0u));
        desc.type_tag = (uint32_t)(sv->imm >> 32);
      }
      dv->x = (uint32_t)(sv->imm & 0xffffffffu); /* signed displacement bits */
      dv->y = air_arena32_intern_access(a, desc);
    } else {
      dv->imm = sv->imm;
    }
    if (sv->line || sv->debug_location) {
      if (a->nlocs >= a->loc_cap) {
        uint32_t nc = a->loc_cap ? a->loc_cap * 2u : 32u;
        AirSourceLocEntry *p = (AirSourceLocEntry *)realloc(a->locs, (size_t)nc * sizeof *p);
        if (!p) goto fail;
        a->locs = p; a->loc_cap = nc;
      }
      a->locs[a->nlocs++] = (AirSourceLocEntry){i, sv->line, sv->debug_location};
    }
    if (sv->symbol_kind || (sv->aux && (sv->aux < 0 || sv->aux > 65535))) {
      if (a->nsyms >= a->sym_cap) {
        uint32_t nc = a->sym_cap ? a->sym_cap * 2u : 16u;
        AirSymbolSideEntry *p = (AirSymbolSideEntry *)realloc(a->syms, (size_t)nc * sizeof *p);
        if (!p) goto fail;
        a->syms = p; a->sym_cap = nc;
      }
      a->syms[a->nsyms++] = (AirSymbolSideEntry){i, (uint16_t)sv->symbol_kind, 0, sv->symbol_id, sv->aux};
    }
  }
  return 1;
fail:
  air_arena32_free(a);
  return 0;
}

static inline size_t air_arena32_total_bytes(const AirSsaArena32 *a) {
  if (!a) return 0;
  return (size_t)a->nv * sizeof(AirValue32) +
         (size_t)a->nb * sizeof(AirBlock) +
         (size_t)(a->nedges ? a->nedges + 1u : 0u) * sizeof(uint32_t) +
         (size_t)a->nedge_args * sizeof(uint32_t) +
         (size_t)a->ntypes * sizeof(AirTypeIntern) +
         (size_t)(a->naccesses ? a->naccesses + 1u : 0u) * sizeof(AirMemAccess) +
         (size_t)a->nlocs * sizeof(AirSourceLocEntry) +
         (size_t)a->nsyms * sizeof(AirSymbolSideEntry);
}

static inline size_t air_fn56_total_bytes(const AirFunction *f) {
  if (!f) return 0;
  return (size_t)f->nv * sizeof(AirValue) +
         (size_t)f->nb * sizeof(AirBlock) +
         (size_t)(f->nedges ? f->nedges + 1u : 0u) * sizeof(uint32_t) +
         (size_t)f->nedge_args * sizeof(uint32_t) +
         (size_t)(f->block_lines ? f->nb : 0u) * sizeof(int) +
         (size_t)(f->naccesses ? f->naccesses + 1u : 0u) * sizeof(AirMemAccess);
}
