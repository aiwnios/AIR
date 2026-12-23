/* Unified HolyC/C23 reflection registry implementation and .air.reflect codec.
 *
 * Design notes:
 * - All strings are copied into a contiguous NUL-terminated arena (str_pool)
 *   so callers may discard temporary frontend AST strings or ELF buffers.
 *   Because realloc may relocate str_pool, pointer fields are rebased whenever
 *   the arena grows.
 * - Lookups by name or 64-bit FNV-1a hash use power-of-two open-addressing
 *   tables with linear probing, keeping lookup O(1) without extra heap nodes.
 * - The binary `.air.reflect` format is strictly little-endian with explicit
 *   field widths and bounds checks on decode so airdb can safely read sections
 *   from untrusted or truncated executables. */
#include "air/reflect.h"

#include <stdlib.h>
#include <string.h>

/* Serialized header layout (32 bytes, little-endian):
 *   0..3   magic ("ARRF")
 *   4..7   version (2)
 *   8..11  type_count
 *   12..15 member_count
 *   16..19 enum_val_count
 *   20..23 func_count
 *   24..27 param_type_count
 *   28..31 str_len
 * Everything after the header is variable length: unsigned LEB128 fields
 * (zigzag for signed deltas) and per-record presence masks. */
enum {
  REFLECT_HDR_SIZE = 32u,
};

static void wr32(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)(v & 0xffu);
  p[1] = (uint8_t)((v >> 8) & 0xffu);
  p[2] = (uint8_t)((v >> 16) & 0xffu);
  p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static void wr64(uint8_t *p, uint64_t v) {
  wr32(p, (uint32_t)(v & 0xffffffffu));
  wr32(p + 4, (uint32_t)(v >> 32));
}

static uint32_t rd32(const uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
         ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t rd64(const uint8_t *p) {
  return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32);
}

/* Unsigned LEB128 and zigzag signed values. The decoder never reads past
 * `end`, so a truncated or hostile section cannot overrun the buffer. */
static uint8_t *put_uvar(uint8_t *p, uint64_t v) {
  while (v >= 0x80u) {
    *p++ = (uint8_t)(v | 0x80u);
    v >>= 7;
  }
  *p++ = (uint8_t)v;
  return p;
}

static int get_uvar_slow(const uint8_t **pp, const uint8_t *end, uint64_t *out) {
  const uint8_t *p = *pp;
  uint64_t v = 0;
  unsigned shift = 0;
  while (p < end) {
    uint8_t byte = *p++;
    v |= (uint64_t)(byte & 0x7fu) << shift;
    if (!(byte & 0x80u)) {
      *pp = p;
      *out = v;
      return 1;
    }
    shift += 7;
    if (shift >= 64) break;
  }
  return 0;
}

/* One- and two-byte values dominate every record, so peel them off before
 * entering the shift/accumulate loop. */
static inline int get_uvar(const uint8_t **pp, const uint8_t *end, uint64_t *out) {
  const uint8_t *p = *pp;
  if (p < end) {
    uint8_t b0 = p[0];
    if (b0 < 0x80u) {
      *out = b0;
      *pp = p + 1;
      return 1;
    }
    if (p + 1 < end && !(p[1] & 0x80u)) {
      *out = (uint64_t)(b0 & 0x7fu) | ((uint64_t)p[1] << 7);
      *pp = p + 2;
      return 1;
    }
  }
  return get_uvar_slow(pp, end, out);
}

static uint8_t *put_svar(uint8_t *p, int64_t v) {
  uint64_t uv = (uint64_t)v;
  return put_uvar(p, (uv << 1) ^ (0u - (uv >> 63)));
}

static inline int get_svar(const uint8_t **pp, const uint8_t *end, int64_t *out) {
  uint64_t u = 0;
  if (!get_uvar(pp, end, &u)) return 0;
  *out = (int64_t)((u >> 1) ^ (0u - (u & 1u)));
  return 1;
}

uint64_t air_reflect_hash_name(const char *name) {
  uint64_t h = UINT64_C(14695981039346656037);
  if (!name) return h;
  for (const unsigned char *p = (const unsigned char *)name; *p; ++p) {
    h ^= (uint64_t)*p;
    h *= UINT64_C(1099511628211);
  }
  return h;
}

const char *air_reflect_kind_name(AirReflectKind kind) {
  switch (kind) {
    case AIR_REFLECT_VOID: return "void";
    case AIR_REFLECT_BOOL: return "bool";
    case AIR_REFLECT_INTEGER: return "int";
    case AIR_REFLECT_FLOAT: return "float";
    case AIR_REFLECT_POINTER: return "ptr";
    case AIR_REFLECT_ARRAY: return "array";
    case AIR_REFLECT_STRUCT: return "struct";
    case AIR_REFLECT_UNION: return "union";
    case AIR_REFLECT_ENUM: return "enum";
    case AIR_REFLECT_COMPLEX: return "complex";
    case AIR_REFLECT_VECTOR: return "vector";
    case AIR_REFLECT_FUNCTION: return "function";
  }
  return "unknown";
}

const char *air_reflect_abi_kind_name(uint32_t abi_kind) {
  switch (abi_kind) {
    case AIR_REFLECT_ABI_KIND_SYSV_AMD64: return "sysv-amd64";
    case AIR_REFLECT_ABI_KIND_HOLYC_REG: return "holyc-reg";
    case AIR_REFLECT_ABI_KIND_AAPCS64: return "aapcs64";
    case AIR_REFLECT_ABI_KIND_RISCV_LP64D: return "riscv-lp64d";
    case AIR_REFLECT_ABI_KIND_S390X_ELF: return "s390x-elf";
    case AIR_REFLECT_ABI_KIND_WIN64: return "win64";
    default: return "unknown";
  }
}

static int grow_array(void **ptr, size_t *cap, size_t need, size_t elem_size) {
  if (need <= *cap) return 1;
  size_t next = *cap ? *cap : 32;
  while (next < need) {
    if (next > SIZE_MAX / 2 / elem_size) return 0;
    next *= 2;
  }
  void *q = realloc(*ptr, next * elem_size);
  if (!q) return 0;
  *ptr = q;
  *cap = next;
  return 1;
}

/* Rebase a name that pointed into the old [old_base, old_base+old_len) pool.
 * Integer addresses are compared because the old allocation is already freed;
 * names outside that range (NULL, static strings) are left untouched. */
static char *rebase_one(char *p, uintptr_t old_base, size_t old_len,
                        uintptr_t new_base) {
  uintptr_t addr = (uintptr_t)p;
  if (!p || addr < old_base || addr - old_base >= old_len) return p;
  return (char *)(addr - old_base + new_base);
}

static void rebase_str_ptrs(AirReflectRegistry *reg, const char *old_base,
                            size_t old_len) {
  if (!old_base || old_base == reg->str_pool) return;
  uintptr_t old_u = (uintptr_t)old_base, new_u = (uintptr_t)reg->str_pool;
#define AIR_REBASE(arr, n) \
  for (size_t i = 0; i < reg->n; ++i) \
    reg->arr[i].name = rebase_one(reg->arr[i].name, old_u, old_len, new_u)
  AIR_REBASE(types, type_count);
  AIR_REBASE(members, member_count);
  AIR_REBASE(enum_vals, enum_val_count);
  AIR_REBASE(funcs, func_count);
#undef AIR_REBASE
}

/* (Re)build the string dedupe index from the current arena. Offsets, not
 * pointers, are stored, so the index survives str_pool reallocation. */
static int str_index_rehash(AirReflectRegistry *reg, size_t min_cap) {
  size_t cap = reg->str_hash_cap ? reg->str_hash_cap : 128;
  while (cap < min_cap) {
    if (cap > SIZE_MAX / 2) return 0;
    cap *= 2;
  }
  AirReflectHashSlot *slots = calloc(cap, sizeof *slots);
  if (!slots) return 0;
  size_t count = 0;
  for (size_t off = 0; off < reg->str_len; ) {
    const char *s = reg->str_pool + off;
    size_t len = strlen(s);
    if (len && off < UINT32_MAX) {
      uint64_t h = air_reflect_hash_name(s);
      size_t mask = cap - 1, pos = (size_t)(h & mask);
      while (slots[pos].index_plus_one) pos = (pos + 1) & mask;
      slots[pos] = (AirReflectHashSlot){h, (uint32_t)off + 1u};
      ++count;
    }
    off += len + 1;
  }
  free(reg->str_hash);
  reg->str_hash = slots;
  reg->str_hash_cap = cap;
  reg->str_hash_count = count;
  return 1;
}

/* Ensure offset 0 of str_pool is always the empty string "" so absent names
 * have a valid canonical offset and never require NULL checks when printing. */
static const char *intern_str(AirReflectRegistry *reg, const char *s) {
  if (!s) s = "";
  size_t len = strlen(s);
  if (reg->str_len == 0) {
    char *old = reg->str_pool;
    if (!grow_array((void **)&reg->str_pool, &reg->str_cap, 256, 1)) return NULL;
    reg->str_pool[0] = '\0';
    reg->str_len = 1;
    rebase_str_ptrs(reg, old, 0);
  }
  if (!len) return reg->str_pool;
  if (!reg->str_hash_cap || (reg->str_hash_count + 1) * 2 > reg->str_hash_cap) {
    if (!str_index_rehash(reg, reg->str_hash_cap ? reg->str_hash_cap * 2 : 128))
      return NULL;
  }
  uint64_t hash = air_reflect_hash_name(s);
  size_t mask = reg->str_hash_cap - 1;
  size_t pos = (size_t)(hash & mask);
  while (reg->str_hash[pos].index_plus_one) {
    uint32_t off = reg->str_hash[pos].index_plus_one - 1u;
    if (reg->str_hash[pos].hash == hash && off < reg->str_len &&
        !strcmp(reg->str_pool + off, s))
      return reg->str_pool + off;
    pos = (pos + 1) & mask;
  }
  if (len > SIZE_MAX - 1 - reg->str_len) return NULL;
  size_t need = reg->str_len + len + 1;
  char *old = reg->str_pool;
  size_t old_len = reg->str_len;
  if (!grow_array((void **)&reg->str_pool, &reg->str_cap, need, 1)) return NULL;
  rebase_str_ptrs(reg, old, old_len);
  size_t offset = reg->str_len;
  char *dst = reg->str_pool + offset;
  memcpy(dst, s, len + 1);
  reg->str_len += len + 1;
  if (offset < UINT32_MAX) {
    reg->str_hash[pos] = (AirReflectHashSlot){hash, (uint32_t)offset + 1u};
    ++reg->str_hash_count;
  }
  return dst;
}

static uint32_t str_offset(const AirReflectRegistry *reg, const char *s) {
  if (!s || !reg->str_pool || !*s) return 0;
  ptrdiff_t off = s - reg->str_pool;
  if (off < 0 || (size_t)off >= reg->str_len) return 0;
  return (uint32_t)off;
}

static int hash_insert_slot(AirReflectHashSlot *tbl, size_t cap, uint64_t hash, uint32_t idx_plus_one) {
  if (!cap) return 0;
  size_t mask = cap - 1;
  size_t pos = (size_t)(hash & mask);
  for (size_t probe = 0; probe < cap; ++probe) {
    size_t i = (pos + probe) & mask;
    if (!tbl[i].index_plus_one) {
      tbl[i].hash = hash;
      tbl[i].index_plus_one = idx_plus_one;
      return 1;
    }
  }
  return 0;
}

static int rehash_table(AirReflectHashSlot **tbl_ptr, size_t *cap_ptr, size_t need_entries,
                        int is_func, const AirReflectRegistry *reg) {  size_t cap = *cap_ptr;
  if (cap && need_entries * 2 <= cap) return 1;
  size_t next = cap ? cap * 2 : 64;
  while (next < need_entries * 2) {
    if (next > SIZE_MAX / 2 / sizeof(AirReflectHashSlot)) return 0;
    next *= 2;
  }
  AirReflectHashSlot *nt = calloc(next, sizeof *nt);
  if (!nt) return 0;
  if (is_func) {
    for (size_t i = 0; i < reg->func_count; ++i) {
      if (reg->funcs[i].name && *reg->funcs[i].name)
        hash_insert_slot(nt, next, reg->funcs[i].name_hash, (uint32_t)(i + 1));
    }
  } else {
    for (size_t i = 0; i < reg->type_count; ++i) {
      if (reg->types[i].name && *reg->types[i].name)
        hash_insert_slot(nt, next, reg->types[i].name_hash, (uint32_t)(i + 1));
    }
  }
  free(*tbl_ptr);
  *tbl_ptr = nt;
  *cap_ptr = next;
  return 1;
}

static void desc_walk_dispose(struct AirReflectDescWalk *w);

/* Code-address index for functions. Addresses are hashed with a splitmix
 * finalizer so sequential code addresses spread across the table. */
static uint64_t addr_hash_key(uint64_t addr) {
  uint64_t x = addr;
  x ^= x >> 33;
  x *= UINT64_C(0xff51afd7ed558ccd);
  x ^= x >> 33;
  x *= UINT64_C(0xc4ceb9fe1a85ec53);
  return x ^ (x >> 33);
}

static int addr_index_rehash(AirReflectRegistry *reg, size_t need_entries) {
  size_t cap = reg->addr_hash_cap;
  if (cap && need_entries * 2 <= cap) return 1;
  size_t next = cap ? cap * 2 : 64;
  while (next < need_entries * 2) {
    if (next > SIZE_MAX / 2 / sizeof(AirReflectHashSlot)) return 0;
    next *= 2;
  }
  AirReflectHashSlot *nt = calloc(next, sizeof *nt);
  if (!nt) return 0;
  size_t mask = next - 1;
  for (size_t i = 0; i < reg->func_count; ++i) {
    uint64_t addr = reg->funcs[i].addr;
    if (!addr) continue;
    size_t pos = (size_t)(addr_hash_key(addr) & mask);
    while (nt[pos].index_plus_one) pos = (pos + 1) & mask;
    nt[pos] = (AirReflectHashSlot){addr_hash_key(addr), (uint32_t)(i + 1)};
  }
  free(reg->addr_hash);
  reg->addr_hash = nt;
  reg->addr_hash_cap = next;
  return 1;
}

/* Insert only the first owner of an address, matching the linear scan it
 * replaces (which returned the lowest function index). */
static void addr_index_insert(AirReflectRegistry *reg, uint64_t addr, uint32_t idx_plus_one) {
  if (!addr || !reg->addr_hash_cap) return;
  uint64_t h = addr_hash_key(addr);
  size_t mask = reg->addr_hash_cap - 1;
  size_t pos = (size_t)(h & mask);
  while (reg->addr_hash[pos].index_plus_one) {
    uint32_t other = reg->addr_hash[pos].index_plus_one;
    if (other <= reg->func_count && reg->funcs[other - 1].addr == addr) return;
    pos = (pos + 1) & mask;
  }
  reg->addr_hash[pos] = (AirReflectHashSlot){h, idx_plus_one};
}

void air_reflect_init(AirReflectRegistry *reg) {
  if (!reg) return;
  memset(reg, 0, sizeof *reg);
}

void air_reflect_free(AirReflectRegistry *reg) {
  if (!reg) return;
  free(reg->types);
  free(reg->members);
  free(reg->enum_vals);
  free(reg->funcs);
  free(reg->param_types);
  free(reg->str_pool);
  free(reg->type_hash);
  free(reg->func_hash);
  free(reg->addr_hash);
  free(reg->str_hash);
  desc_walk_dispose(reg->desc_walk);
  memset(reg, 0, sizeof *reg);
}

AirReflectTypeId air_reflect_add_type(AirReflectRegistry *reg,
                                      const char *name,
                                      AirReflectKind kind,
                                      AirStorageKind storage,
                                      uint32_t byte_size,
                                      uint32_t align,
                                      uint32_t bits,
                                      uint32_t flags) {
  if (!reg || reg->type_count >= UINT32_MAX - 1) return AIR_REFLECT_TYPE_NONE;
  if (!grow_array((void **)&reg->types, &reg->type_cap, reg->type_count + 1, sizeof *reg->types))
    return AIR_REFLECT_TYPE_NONE;
  const char *interned = intern_str(reg, name);
  if (!interned) return AIR_REFLECT_TYPE_NONE;
  AirReflectTypeId id = (AirReflectTypeId)(reg->type_count + 1);
  uint64_t hash = (name && *name) ? air_reflect_hash_name(name) : 0;
  AirReflectTypeEntry *e = &reg->types[reg->type_count++];
  memset(e, 0, sizeof *e);
  e->id = id;
  e->name_hash = hash;
  e->name = interned;
  e->kind = kind;
  e->storage = storage;
  e->byte_size = byte_size;
  e->align = align ? align : 1u;
  e->bits = bits;
  e->flags = flags;
  if (name && *name) {
    if (rehash_table(&reg->type_hash, &reg->type_hash_cap, reg->type_count, 0, reg))
      hash_insert_slot(reg->type_hash, reg->type_hash_cap, hash, id);
  }
  return id;
}

int air_reflect_add_members(AirReflectRegistry *reg,
                            AirReflectTypeId type_id,
                            const AirReflectMember *members,
                            uint32_t count) {
  if (!reg || !type_id || type_id > reg->type_count || (!count)) return 0;
  if (!members) return 0;
  if (reg->member_count > UINT32_MAX - count) return 0;
  if (!grow_array((void **)&reg->members, &reg->member_cap, reg->member_count + count, sizeof *reg->members))
    return 0;
  uint32_t first = (uint32_t)reg->member_count;
  for (uint32_t i = 0; i < count; ++i) {
    const char *iname = intern_str(reg, members[i].name);
    if (!iname) return 0;
    AirReflectMember *dst = &reg->members[reg->member_count++];
    *dst = members[i];
    dst->name = iname;
  }
  AirReflectTypeEntry *te = &reg->types[type_id - 1];
  if (!te->member_count) {
    te->first_member = first;
    te->member_count = count;
  } else if (te->first_member + te->member_count == first) {
    te->member_count += count;
  } else {
    te->first_member = first;
    te->member_count = count;
  }
  return 1;
}

int air_reflect_add_enum_values(AirReflectRegistry *reg,
                                AirReflectTypeId type_id,
                                const AirReflectEnumValue *vals,
                                uint32_t count) {
  if (!reg || !type_id || type_id > reg->type_count || !count || !vals) return 0;
  if (reg->enum_val_count > UINT32_MAX - count) return 0;
  if (!grow_array((void **)&reg->enum_vals, &reg->enum_val_cap,
                  reg->enum_val_count + count, sizeof *reg->enum_vals))
    return 0;
  uint32_t first = (uint32_t)reg->enum_val_count;
  for (uint32_t i = 0; i < count; ++i) {
    const char *iname = intern_str(reg, vals[i].name);
    if (!iname) return 0;
    AirReflectEnumValue *dst = &reg->enum_vals[reg->enum_val_count++];
    dst->name = iname;
    dst->value = vals[i].value;
  }
  AirReflectTypeEntry *te = &reg->types[type_id - 1];
  if (!te->enum_val_count) {
    te->first_enum_val = first;
    te->enum_val_count = count;
  } else if (te->first_enum_val + te->enum_val_count == first) {
    te->enum_val_count += count;
  } else {
    te->first_enum_val = first;
    te->enum_val_count = count;
  }
  return 1;
}

uint32_t air_reflect_add_func(AirReflectRegistry *reg,
                              const char *name,
                              AirReflectTypeId ret_type,
                              const AirReflectTypeId *params,
                              uint32_t param_count,
                              uint64_t addr,
                              uint32_t abi_kind,
                              uint32_t flags) {
  if (!reg || !name || !*name || reg->func_count >= UINT32_MAX - 1) return 0;
  if (param_count && !params) return 0;
  if (param_count && reg->param_type_count > UINT32_MAX - param_count) return 0;
  if (!grow_array((void **)&reg->funcs, &reg->func_cap, reg->func_count + 1, sizeof *reg->funcs))
    return 0;
  uint32_t first_param = (uint32_t)reg->param_type_count;
  if (param_count) {
    if (!grow_array((void **)&reg->param_types, &reg->param_type_cap,
                    reg->param_type_count + param_count, sizeof *reg->param_types))
      return 0;
    memcpy(reg->param_types + first_param, params, (size_t)param_count * sizeof *params);
    reg->param_type_count += param_count;
  }
  const char *iname = intern_str(reg, name);
  if (!iname) return 0;
  uint64_t hash = air_reflect_hash_name(name);
  uint32_t idx_plus_one = (uint32_t)(reg->func_count + 1);
  AirReflectFunc *f = &reg->funcs[reg->func_count++];
  memset(f, 0, sizeof *f);
  f->name_hash = hash;
  f->name = iname;
  f->ret_type = ret_type;
  f->first_param = first_param;
  f->param_count = param_count;
  f->addr = addr;
  f->abi_kind = abi_kind;
  f->flags = flags;
  if (rehash_table(&reg->func_hash, &reg->func_hash_cap, reg->func_count, 1, reg))
    hash_insert_slot(reg->func_hash, reg->func_hash_cap, hash, idx_plus_one);
  if (addr) {
    if (addr_index_rehash(reg, reg->func_count))
      addr_index_insert(reg, addr, idx_plus_one);
  }
  return idx_plus_one;
}

typedef struct {
  const AirReflectType *desc;
  AirReflectTypeId id;
  uint64_t fingerprint;
} DescBinding;

typedef struct AirReflectDescWalk {
  DescBinding *nodes;
  size_t len, cap;
  /* index + 1 in nodes; 0 means vacant */
  size_t *slots, slot_cap;
} DescWalk;

static size_t desc_hash(const AirReflectType *desc) {
  uintptr_t x = (uintptr_t)desc;
  x ^= x >> 17;
  x *= (uintptr_t)UINT32_C(0xed5ad4bb);
  return (size_t)(x ^ (x >> 11));
}

/* Descriptor addresses can be reused for different content, so the memo
 * stores the shape that was registered at each address and only reuses an
 * entry when it still matches. */
static uint64_t desc_fingerprint(const AirReflectType *d) {
  uint64_t h = UINT64_C(1469598103934665603);
  uint64_t w[] = {(uint64_t)d->kind, (uint64_t)d->storage, d->size, d->align,
                  d->bits, d->flags, d->count, d->stride, d->nfields,
                  (uint64_t)(uintptr_t)d->element, (uint64_t)(uintptr_t)d->fields};
  for (size_t i = 0; i < sizeof w / sizeof w[0]; ++i) {
    h ^= w[i];
    h *= UINT64_C(1099511628211);
  }
  return h;
}

/* Publish an ID before walking child edges. The descriptors form a graph
 * (e.g. struct Node { struct Node *left, *right; }), not a tree. Root
 * descriptors always get a fresh entry: callers rely on registering the same
 * descriptor twice yielding two IDs. Nested descriptors are shared through
 * the registry-wide memo when address and shape both match. */
static AirReflectTypeId desc_intern(AirReflectRegistry *reg, DescWalk *w,
                                   const char *name, const AirReflectType *desc,
                                   int root) {
  if (!desc) return AIR_REFLECT_TYPE_NONE;
  uint64_t fingerprint = desc_fingerprint(desc);
  if (!w->slot_cap || w->len >= w->slot_cap / 2) {
    if (w->slot_cap > SIZE_MAX / 2 / sizeof *w->slots) return AIR_REFLECT_TYPE_NONE;
    size_t cap = w->slot_cap ? w->slot_cap * 2 : 32;
    size_t *slots = calloc(cap, sizeof *slots);
    if (!slots) return AIR_REFLECT_TYPE_NONE;
    for (size_t i = 0; i < w->len; ++i) {
      size_t pos = desc_hash(w->nodes[i].desc) & (cap - 1);
      while (slots[pos]) pos = (pos + 1) & (cap - 1);
      slots[pos] = i + 1;
    }
    free(w->slots);
    w->slots = slots;
    w->slot_cap = cap;
  }
  size_t pos = desc_hash(desc) & (w->slot_cap - 1);
  while (w->slots[pos]) {
    const DescBinding *n = &w->nodes[w->slots[pos] - 1];
    if (n->desc == desc) {
      if (!root && n->fingerprint == fingerprint) return n->id;
      break;
    }
    pos = (pos + 1) & (w->slot_cap - 1);
  }
  if (!grow_array((void **)&w->nodes, &w->cap, w->len + 1, sizeof *w->nodes))
    return AIR_REFLECT_TYPE_NONE;
  AirReflectTypeId id = air_reflect_add_type(reg, name, desc->kind, desc->storage,
                                             desc->size, desc->align, desc->bits, desc->flags);
  if (!id) return AIR_REFLECT_TYPE_NONE;
  w->nodes[w->len] = (DescBinding){desc, id, fingerprint};
  w->slots[pos] = ++w->len;
  AirReflectAbi abi = {0};
  int abi_ok = air_reflect_abi_words(desc, &abi);
  int abi_mem = air_reflect_abi_memory(desc);
  AirReflectTypeEntry *te = &reg->types[id - 1];
  te->natural_align = desc->natural_align;
  te->count = (uint64_t)desc->count;
  te->stride = desc->stride;
  te->abi_words[0] = abi_ok ? abi.word[0] : 0;
  te->abi_words[1] = abi_ok ? abi.word[1] : 0;
  te->abi_memory = (uint8_t)(abi_mem ? 1 : 0);

  return id;
}

static int desc_edges(AirReflectRegistry *reg, DescWalk *w, DescBinding node) {
  const AirReflectType *desc = node.desc;
  if (desc->element && (desc->kind == AIR_REFLECT_POINTER ||
                        desc->kind == AIR_REFLECT_ARRAY ||
                        desc->kind == AIR_REFLECT_COMPLEX ||
                        desc->kind == AIR_REFLECT_FUNCTION)) {
    AirReflectTypeId elem_id = desc_intern(reg, w, "", desc->element, 0);
    if (!elem_id) return 0;
    reg->types[node.id - 1].element_type = elem_id;
  }
  if ((desc->kind == AIR_REFLECT_STRUCT || desc->kind == AIR_REFLECT_UNION) &&
      desc->nfields && desc->fields) {
    AirReflectMember *buf = calloc(desc->nfields, sizeof *buf);
    if (!buf) return 0;
    for (unsigned i = 0; i < desc->nfields; ++i) {
      const AirReflectField *f = &desc->fields[i];
      AirReflectTypeId ft_id = desc_intern(reg, w, "", &f->type, 0);
      if (!ft_id) { free(buf); return 0; }
      buf[i].name = f->name ? f->name : "";
      buf[i].offset = f->offset;
      buf[i].byte_size = f->type.size;
      buf[i].align = f->type.align ? f->type.align : 1u;
      buf[i].bit_offset = f->bit_offset;
      buf[i].bit_width = f->bit_width;
      buf[i].type_id = ft_id;
      buf[i].flags = 0;
      if (f->bit_width || (f->flags & AIR_REFLECT_FIELD_BITFIELD))
        buf[i].flags |= AIR_REFLECT_MEMBER_BITFIELD;
      if (!f->name || !*f->name)
        buf[i].flags |= AIR_REFLECT_MEMBER_ANONYMOUS;
      if (f->type.flags & AIR_REFLECT_FLEXIBLE)
        buf[i].flags |= AIR_REFLECT_MEMBER_FLEXIBLE;
      if (f->type.flags & AIR_REFLECT_UNSIGNED)
        buf[i].flags |= AIR_REFLECT_MEMBER_UNSIGNED;
    }
    int ok = air_reflect_add_members(reg, node.id, buf, desc->nfields);
    free(buf);
    if (!ok) return 0;
  }
  return 1;
}

static AirReflectTypeId register_desc_graph(AirReflectRegistry *reg, DescWalk *w,
                                           const char *name, const AirReflectType *desc) {
  size_t first = w->len;
  AirReflectTypeId id = desc_intern(reg, w, name, desc, 1);
  /* desc_edges may grow w->nodes. Pass a copy, never a pointer into it.
   * Nodes from earlier calls already had their edges published. */
  for (size_t i = first; id && i < w->len; ++i)
    if (!desc_edges(reg, w, w->nodes[i])) id = AIR_REFLECT_TYPE_NONE;
  return id;
}

AirReflectTypeId air_reflect_register_type_desc(AirReflectRegistry *reg,
                                                const char *name,
                                                const AirReflectType *desc) {
  if (!reg || !desc) return AIR_REFLECT_TYPE_NONE;
  /* The memo lives in the registry: the same cached descriptor reached by a
   * later top-level type is registered once, not once per registration. */
  if (!reg->desc_walk && !(reg->desc_walk = calloc(1, sizeof *reg->desc_walk)))
    return AIR_REFLECT_TYPE_NONE;
  DescWalk *w = reg->desc_walk;
  return register_desc_graph(reg, w, name, desc);
}

AirReflectTypeId air_reflect_register_transient_type_desc(
    AirReflectRegistry *reg, const char *name, const AirReflectType *desc) {
  if (!reg || !desc) return AIR_REFLECT_TYPE_NONE;
  DescWalk w = {0};
  const AirReflectTypeId id = register_desc_graph(reg, &w, name, desc);
  free(w.nodes);
  free(w.slots);
  return id;
}

static void desc_walk_dispose(struct AirReflectDescWalk *w) {
  if (!w) return;
  free(w->nodes);
  free(w->slots);
  free(w);
}

const AirReflectTypeEntry *air_reflect_find_type_by_id(const AirReflectRegistry *reg,
                                                       AirReflectTypeId id) {
  if (!reg || !id || id > reg->type_count) return NULL;
  return &reg->types[id - 1];
}

const AirReflectTypeEntry *air_reflect_find_type_by_hash(const AirReflectRegistry *reg,
                                                         uint64_t hash) {
  if (!reg || !reg->type_hash_cap || !hash) return NULL;
  size_t mask = reg->type_hash_cap - 1;
  size_t pos = (size_t)(hash & mask);
  for (size_t probe = 0; probe < reg->type_hash_cap; ++probe) {
    const AirReflectHashSlot *s = &reg->type_hash[(pos + probe) & mask];
    if (!s->index_plus_one) return NULL;
    if (s->hash == hash && s->index_plus_one <= reg->type_count)
      return &reg->types[s->index_plus_one - 1];
  }
  return NULL;
}

const AirReflectTypeEntry *air_reflect_find_type(const AirReflectRegistry *reg,
                                                 const char *name) {
  if (!reg || !name || !*name) return NULL;
  uint64_t hash = air_reflect_hash_name(name);
  if (reg->type_hash_cap) {
    size_t mask = reg->type_hash_cap - 1;
    size_t pos = (size_t)(hash & mask);
    for (size_t probe = 0; probe < reg->type_hash_cap; ++probe) {
      const AirReflectHashSlot *s = &reg->type_hash[(pos + probe) & mask];
      if (!s->index_plus_one) break;
      if (s->hash == hash && s->index_plus_one <= reg->type_count) {
        const AirReflectTypeEntry *te = &reg->types[s->index_plus_one - 1];
        if (te->name && !strcmp(te->name, name)) return te;
      }
    }
  }
  return NULL;
}

const AirReflectMember *air_reflect_find_member(const AirReflectRegistry *reg,
                                                AirReflectTypeId type_id,
                                                const char *member_name) {
  const AirReflectTypeEntry *te = air_reflect_find_type_by_id(reg, type_id);
  if (!te || !member_name || !*member_name) return NULL;
  for (uint32_t i = 0; i < te->member_count; ++i) {
    size_t idx = (size_t)te->first_member + i;
    if (idx >= reg->member_count) break;
    const AirReflectMember *m = &reg->members[idx];
    if (m->name && !strcmp(m->name, member_name)) return m;
  }
  return NULL;
}

const AirReflectFunc *air_reflect_find_func_by_hash(const AirReflectRegistry *reg,
                                                    uint64_t hash) {
  if (!reg || !reg->func_hash_cap || !hash) return NULL;
  size_t mask = reg->func_hash_cap - 1;
  size_t pos = (size_t)(hash & mask);
  for (size_t probe = 0; probe < reg->func_hash_cap; ++probe) {
    const AirReflectHashSlot *s = &reg->func_hash[(pos + probe) & mask];
    if (!s->index_plus_one) return NULL;
    if (s->hash == hash && s->index_plus_one <= reg->func_count)
      return &reg->funcs[s->index_plus_one - 1];
  }
  return NULL;
}

const AirReflectFunc *air_reflect_find_func(const AirReflectRegistry *reg,
                                            const char *name) {
  if (!reg || !name || !*name) return NULL;
  uint64_t hash = air_reflect_hash_name(name);
  if (reg->func_hash_cap) {
    size_t mask = reg->func_hash_cap - 1;
    size_t pos = (size_t)(hash & mask);
    for (size_t probe = 0; probe < reg->func_hash_cap; ++probe) {
      const AirReflectHashSlot *s = &reg->func_hash[(pos + probe) & mask];
      if (!s->index_plus_one) break;
      if (s->hash == hash && s->index_plus_one <= reg->func_count) {
        const AirReflectFunc *f = &reg->funcs[s->index_plus_one - 1];
        if (f->name && !strcmp(f->name, name)) return f;
      }
    }
  }
  return NULL;
}

const AirReflectFunc *air_reflect_find_func_by_addr(const AirReflectRegistry *reg,
                                                    uint64_t addr) {
  if (!reg || !addr || !reg->addr_hash_cap) return NULL;
  uint64_t h = addr_hash_key(addr);
  size_t mask = reg->addr_hash_cap - 1;
  for (size_t probe = 0; probe < reg->addr_hash_cap; ++probe) {
    const AirReflectHashSlot *s = &reg->addr_hash[(h + probe) & mask];
    if (!s->index_plus_one) return NULL;
    if (s->index_plus_one <= reg->func_count &&
        reg->funcs[s->index_plus_one - 1].addr == addr)
      return &reg->funcs[s->index_plus_one - 1];
  }
  return NULL;
}

/* v2 presence masks. Every optional field is absent when zero/derivable. */
enum {
  REFLECT_TYPE_NAME = 1u << 0,
  REFLECT_TYPE_BITS = 1u << 1,
  REFLECT_TYPE_ELEMENT = 1u << 2,
  REFLECT_TYPE_ENUM_COUNT = 1u << 3,
  REFLECT_TYPE_ABI_WORDS = 1u << 4,
  REFLECT_TYPE_ABI_MEMORY = 1u << 5,
  REFLECT_TYPE_FLAGS = 1u << 6,
  REFLECT_TYPE_NATURAL_ALIGN = 1u << 7,
  REFLECT_TYPE_COUNT = 1u << 8,
  REFLECT_TYPE_STRIDE = 1u << 9,
  REFLECT_TYPE_NAME_HASH = 1u << 10,
  REFLECT_TYPE_ID = 1u << 11,
};

enum {
  REFLECT_MEMBER_BITFIELD = 1u << 0,
  REFLECT_MEMBER_FLAGS = 1u << 1,
  REFLECT_MEMBER_SIZE = 1u << 2,
};

enum {
  REFLECT_FUNC_FLAGS = 1u << 0,
  REFLECT_FUNC_ADDR = 1u << 1,
  REFLECT_FUNC_NAME_HASH = 1u << 2,
};

int air_reflect_encode_section(const AirReflectRegistry *reg,
                               uint8_t **out_buf,
                               size_t *out_len) {
  if (!reg || !out_buf || !out_len) return 0;
  *out_buf = NULL;
  *out_len = 0;
  size_t str_len = reg->str_len ? reg->str_len : 1u;
  /* Upper bound: every optional field can be a 10-byte varint. */
  size_t cap = REFLECT_HDR_SIZE + str_len + 16u
             + reg->type_count * 140u + reg->member_count * 60u
             + reg->enum_val_count * 20u + reg->func_count * 60u
             + reg->param_type_count * 10u;
  uint8_t *buf = malloc(cap);
  if (!buf) return 0;
  uint8_t *p = buf;

  wr32(p + 0, AIR_REFLECT_MAGIC);
  wr32(p + 4, AIR_REFLECT_FORMAT_VERSION);
  wr32(p + 8, (uint32_t)reg->type_count);
  wr32(p + 12, (uint32_t)reg->member_count);
  wr32(p + 16, (uint32_t)reg->enum_val_count);
  wr32(p + 20, (uint32_t)reg->func_count);
  wr32(p + 24, (uint32_t)reg->param_type_count);
  wr32(p + 28, (uint32_t)str_len);
  p += REFLECT_HDR_SIZE;

  uint32_t prev_first_member = 0;
  for (size_t i = 0; i < reg->type_count; ++i) {
    const AirReflectTypeEntry *t = &reg->types[i];
    uint32_t name_off = str_offset(reg, t->name);
    /* A nonzero cached hash is authoritative (it is set from the interned
     * name and names are immutable); only fall back to recomputing for
     * hand-built entries that left it zero. */
    uint64_t expected_hash = (t->name && *t->name)
                           ? (t->name_hash ? t->name_hash : air_reflect_hash_name(t->name))
                           : 0;
    uint64_t pres = 0;
    if (name_off) pres |= REFLECT_TYPE_NAME;
    if (t->bits) pres |= REFLECT_TYPE_BITS;
    if (t->element_type) pres |= REFLECT_TYPE_ELEMENT;
    if (t->enum_val_count) pres |= REFLECT_TYPE_ENUM_COUNT;
    if (t->abi_words[0] || t->abi_words[1]) pres |= REFLECT_TYPE_ABI_WORDS;
    if (t->abi_memory) pres |= REFLECT_TYPE_ABI_MEMORY;
    if (t->flags) pres |= REFLECT_TYPE_FLAGS;
    if (t->natural_align != t->align) pres |= REFLECT_TYPE_NATURAL_ALIGN;
    if (t->count) pres |= REFLECT_TYPE_COUNT;
    if (t->stride) pres |= REFLECT_TYPE_STRIDE;
    if (t->name_hash != expected_hash) pres |= REFLECT_TYPE_NAME_HASH;
    if (t->id != i + 1u) pres |= REFLECT_TYPE_ID;
    *p++ = (uint8_t)t->kind;
    *p++ = (uint8_t)t->storage;
    p = put_uvar(p, t->byte_size);
    p = put_uvar(p, t->align);
    p = put_uvar(p, t->member_count);
    p = put_svar(p, (int64_t)t->first_member - (int64_t)prev_first_member);
    prev_first_member = t->first_member;
    p = put_uvar(p, pres);
    if (pres & REFLECT_TYPE_NAME) p = put_uvar(p, name_off);
    if (pres & REFLECT_TYPE_BITS) p = put_uvar(p, t->bits);
    if (pres & REFLECT_TYPE_ELEMENT)
      p = put_svar(p, (int64_t)t->element_type - (int64_t)t->id);
    if (pres & REFLECT_TYPE_ENUM_COUNT) p = put_uvar(p, t->enum_val_count);
    if (pres & REFLECT_TYPE_ABI_WORDS) { *p++ = t->abi_words[0]; *p++ = t->abi_words[1]; }
    if (pres & REFLECT_TYPE_ABI_MEMORY) *p++ = t->abi_memory;
    if (pres & REFLECT_TYPE_FLAGS) p = put_uvar(p, t->flags);
    if (pres & REFLECT_TYPE_NATURAL_ALIGN) p = put_uvar(p, t->natural_align);
    if (pres & REFLECT_TYPE_COUNT) p = put_uvar(p, t->count);
    if (pres & REFLECT_TYPE_STRIDE) p = put_uvar(p, t->stride);
    if (pres & REFLECT_TYPE_NAME_HASH) p = put_uvar(p, t->name_hash);
    if (pres & REFLECT_TYPE_ID) p = put_uvar(p, t->id);
  }

  uint32_t prev_type = 0;
  for (size_t i = 0; i < reg->member_count; ++i) {
    const AirReflectMember *m = &reg->members[i];
    const AirReflectTypeEntry *mt = (m->type_id && m->type_id <= reg->type_count)
                                     ? &reg->types[m->type_id - 1u] : NULL;
    int size_derived = mt && m->byte_size == mt->byte_size && m->align == mt->align;
    uint32_t bitfield = (m->bit_offset & 0xffffu) | ((m->bit_width & 0xffffu) << 16);
    uint64_t pres = 0;
    if (bitfield) pres |= REFLECT_MEMBER_BITFIELD;
    if (m->flags) pres |= REFLECT_MEMBER_FLAGS;
    if (!size_derived) pres |= REFLECT_MEMBER_SIZE;
    p = put_uvar(p, str_offset(reg, m->name));
    p = put_svar(p, (int64_t)m->type_id - (int64_t)prev_type);
    prev_type = m->type_id;
    p = put_uvar(p, m->offset);
    p = put_uvar(p, pres);
    if (pres & REFLECT_MEMBER_BITFIELD) p = put_uvar(p, bitfield);
    if (pres & REFLECT_MEMBER_FLAGS) p = put_uvar(p, m->flags);
    if (pres & REFLECT_MEMBER_SIZE) {
      p = put_uvar(p, m->byte_size);
      p = put_uvar(p, m->align);
    }
  }

  for (size_t i = 0; i < reg->enum_val_count; ++i) {
    const AirReflectEnumValue *ev = &reg->enum_vals[i];
    p = put_uvar(p, str_offset(reg, ev->name));
    p = put_svar(p, ev->value);
  }

  uint32_t prev_first_param = 0;
  for (size_t i = 0; i < reg->func_count; ++i) {
    const AirReflectFunc *f = &reg->funcs[i];
    uint64_t expected_hash = (f->name && *f->name)
                           ? (f->name_hash ? f->name_hash : air_reflect_hash_name(f->name))
                           : 0;
    uint64_t pres = 0;
    if (f->flags) pres |= REFLECT_FUNC_FLAGS;
    if (f->addr) pres |= REFLECT_FUNC_ADDR;
    if (f->name_hash != expected_hash) pres |= REFLECT_FUNC_NAME_HASH;
    p = put_uvar(p, str_offset(reg, f->name));
    p = put_uvar(p, f->ret_type);
    p = put_svar(p, (int64_t)f->first_param - (int64_t)prev_first_param);
    prev_first_param = f->first_param;
    p = put_uvar(p, f->param_count);
    p = put_uvar(p, f->abi_kind);
    p = put_uvar(p, pres);
    if (pres & REFLECT_FUNC_FLAGS) p = put_uvar(p, f->flags);
    if (pres & REFLECT_FUNC_ADDR) p = put_uvar(p, f->addr);
    if (pres & REFLECT_FUNC_NAME_HASH) p = put_uvar(p, f->name_hash);
  }

  uint32_t prev_param = 0;
  for (size_t i = 0; i < reg->param_type_count; ++i) {
    p = put_svar(p, (int64_t)reg->param_types[i] - (int64_t)prev_param);
    prev_param = reg->param_types[i];
  }

  if (reg->str_pool && reg->str_len)
    memcpy(p, reg->str_pool, reg->str_len);
  else
    *p = '\0';
  p += str_len;

  *out_len = (size_t)(p - buf);
  *out_buf = buf;
  return 1;
}

int air_reflect_decode_section(AirReflectRegistry *reg,
                               const uint8_t *buf,
                               size_t len) {
  if (!reg || !buf || len < REFLECT_HDR_SIZE) return 0;
  air_reflect_init(reg);

  if (rd32(buf + 0) != AIR_REFLECT_MAGIC ||
      rd32(buf + 4) != AIR_REFLECT_FORMAT_VERSION)
    return 0;
  uint32_t n_types = rd32(buf + 8);
  uint32_t n_members = rd32(buf + 12);
  uint32_t n_enums = rd32(buf + 16);
  uint32_t n_funcs = rd32(buf + 20);
  uint32_t n_params = rd32(buf + 24);
  uint32_t str_len = rd32(buf + 28);
  if (!str_len || str_len > len - REFLECT_HDR_SIZE) return 0;
  if (n_types > SIZE_MAX / sizeof(AirReflectTypeEntry) ||
      n_members > SIZE_MAX / sizeof(AirReflectMember) ||
      n_enums > SIZE_MAX / sizeof(AirReflectEnumValue) ||
      n_funcs > SIZE_MAX / sizeof(AirReflectFunc) ||
      n_params > SIZE_MAX / sizeof(AirReflectTypeId))
    return 0;
  /* Entries live between the header and the string arena and every one of
   * them consumes at least one byte.  Bound the counts by the actual input
   * before allocating so a hostile header cannot request an unbounded heap. */
  size_t records = len - REFLECT_HDR_SIZE - str_len;
  if ((uint64_t)n_types + n_members + n_enums + n_funcs + n_params > records)
    return 0;

  /* The string arena is the tail of the section; records occupy the middle. */
  const uint8_t *end = buf + len - str_len;
  reg->str_pool = malloc(str_len);
  if (!reg->str_pool) return 0;
  memcpy(reg->str_pool, end, str_len);
  reg->str_pool[str_len - 1] = '\0';
  reg->str_len = reg->str_cap = str_len;

  const uint8_t *p = buf + REFLECT_HDR_SIZE;
  uint64_t x = 0;
  int64_t sx = 0;

  if (n_types) {
    reg->types = calloc(n_types, sizeof *reg->types);
    if (!reg->types) goto fail;
    reg->type_count = reg->type_cap = n_types;
    uint32_t enum_cursor = 0;
    uint32_t prev_first = 0;
    for (uint32_t i = 0; i < n_types; ++i) {
      AirReflectTypeEntry *t = &reg->types[i];
      uint64_t pres = 0;
      /* The common record has every leading field in one varint byte. Unpack
       * them together instead of paying a bounds check per field. */
      if ((size_t)(end - p) >= 7 &&
          !((p[0] | p[1] | p[2] | p[3] | p[4] | p[5] | p[6]) & 0x80u)) {
        t->kind = (AirReflectKind)p[0];
        t->storage = (AirStorageKind)p[1];
        t->byte_size = p[2];
        t->align = p[3];
        t->member_count = p[4];
        t->first_member = prev_first + (uint32_t)((p[5] >> 1) ^ (0u - (p[5] & 1u)));
        pres = p[6];
        p += 7;
      } else {
        if (p >= end) goto fail;
        t->kind = (AirReflectKind)*p++;
        if (p >= end) goto fail;
        t->storage = (AirStorageKind)*p++;
        if (!get_uvar(&p, end, &x) || x > UINT32_MAX) goto fail;
        t->byte_size = (uint32_t)x;
        if (!get_uvar(&p, end, &x) || x > UINT32_MAX) goto fail;
        t->align = (uint32_t)x;
        if (!get_uvar(&p, end, &x) || x > UINT32_MAX) goto fail;
        t->member_count = (uint32_t)x;
        if (!get_svar(&p, end, &sx)) goto fail;
        int64_t first = (int64_t)prev_first + sx;
        if (first < 0 || first > UINT32_MAX) goto fail;
        t->first_member = (uint32_t)first;
        if (!get_uvar(&p, end, &pres)) goto fail;
      }
      prev_first = t->first_member;
      t->id = i + 1u;
      t->name = reg->str_pool;
      if (pres & REFLECT_TYPE_NAME) {
        if (!get_uvar(&p, end, &x)) goto fail;
        if (x < str_len) t->name = reg->str_pool + x;
      }
      t->name_hash = (t->name && *t->name) ? air_reflect_hash_name(t->name) : 0;
      t->natural_align = t->align;
      if (pres & REFLECT_TYPE_BITS) {
        if (!get_uvar(&p, end, &x) || x > UINT32_MAX) goto fail;
        t->bits = (uint32_t)x;
      }
      if (pres & REFLECT_TYPE_ELEMENT) {
        if (!get_svar(&p, end, &sx)) goto fail;
        int64_t elem = (int64_t)t->id + sx;
        if (elem < 0 || elem > UINT32_MAX) goto fail;
        t->element_type = (uint32_t)elem;
      }
      if (pres & REFLECT_TYPE_ENUM_COUNT) {
        if (!get_uvar(&p, end, &x) || x > UINT32_MAX) goto fail;
        t->enum_val_count = (uint32_t)x;
      }
      if (pres & REFLECT_TYPE_ABI_WORDS) {
        if (end - p < 2) goto fail;
        t->abi_words[0] = *p++;
        t->abi_words[1] = *p++;
      }
      if (pres & REFLECT_TYPE_ABI_MEMORY) {
        if (p >= end) goto fail;
        t->abi_memory = *p++;
      }
      if (pres & REFLECT_TYPE_FLAGS) {
        if (!get_uvar(&p, end, &x) || x > UINT32_MAX) goto fail;
        t->flags = (uint32_t)x;
      }
      if (pres & REFLECT_TYPE_NATURAL_ALIGN) {
        if (!get_uvar(&p, end, &x) || x > UINT32_MAX) goto fail;
        t->natural_align = (uint32_t)x;
      }
      if (pres & REFLECT_TYPE_COUNT) {
        if (!get_uvar(&p, end, &x)) goto fail;
        t->count = x;
      }
      if (pres & REFLECT_TYPE_STRIDE) {
        if (!get_uvar(&p, end, &x) || x > UINT32_MAX) goto fail;
        t->stride = (uint32_t)x;
      }
      if (pres & REFLECT_TYPE_NAME_HASH) {
        if (!get_uvar(&p, end, &x)) goto fail;
        t->name_hash = x;
      }
      if (pres & REFLECT_TYPE_ID) {
        if (!get_uvar(&p, end, &x) || x > UINT32_MAX) goto fail;
        t->id = (uint32_t)x;
      }
      if (t->enum_val_count) {
        t->first_enum_val = enum_cursor;
        enum_cursor += t->enum_val_count;
      }
      if (t->first_member > n_members || t->member_count > n_members - t->first_member)
        t->member_count = 0;
      if (t->first_enum_val > n_enums || t->enum_val_count > n_enums - t->first_enum_val)
        t->enum_val_count = 0;
    }
  }

  if (n_members) {
    reg->members = calloc(n_members, sizeof *reg->members);
    if (!reg->members) goto fail;
    reg->member_count = reg->member_cap = n_members;
    uint32_t prev_type = 0;
    for (uint32_t i = 0; i < n_members; ++i) {
      AirReflectMember *m = &reg->members[i];
      if (!get_uvar(&p, end, &x)) goto fail;
      m->name = x < str_len ? reg->str_pool + x : reg->str_pool;
      if (!get_svar(&p, end, &sx)) goto fail;
      int64_t type = (int64_t)prev_type + sx;
      if (type < 0 || type > UINT32_MAX) goto fail;
      m->type_id = (uint32_t)type;
      prev_type = m->type_id;
      if (!get_uvar(&p, end, &x)) goto fail;
      m->offset = x;
      uint64_t pres = 0;
      if (!get_uvar(&p, end, &pres)) goto fail;
      if (pres & REFLECT_MEMBER_BITFIELD) {
        if (!get_uvar(&p, end, &x) || x > UINT32_MAX) goto fail;
        m->bit_offset = (uint32_t)x & 0xffffu;
        m->bit_width = ((uint32_t)x >> 16) & 0xffffu;
      }
      if (pres & REFLECT_MEMBER_FLAGS) {
        if (!get_uvar(&p, end, &x) || x > UINT32_MAX) goto fail;
        m->flags = (uint32_t)x;
      }
      if (pres & REFLECT_MEMBER_SIZE) {
        if (!get_uvar(&p, end, &x) || x > UINT32_MAX) goto fail;
        m->byte_size = (uint32_t)x;
        if (!get_uvar(&p, end, &x) || x > UINT32_MAX) goto fail;
        m->align = (uint32_t)x;
      } else if (m->type_id && m->type_id <= n_types) {
        m->byte_size = reg->types[m->type_id - 1u].byte_size;
        m->align = reg->types[m->type_id - 1u].align;
      } else {
        m->align = 1;
      }
    }
  }

  if (n_enums) {
    reg->enum_vals = calloc(n_enums, sizeof *reg->enum_vals);
    if (!reg->enum_vals) goto fail;
    reg->enum_val_count = reg->enum_val_cap = n_enums;
    for (uint32_t i = 0; i < n_enums; ++i) {
      AirReflectEnumValue *ev = &reg->enum_vals[i];
      if (!get_uvar(&p, end, &x)) goto fail;
      ev->name = x < str_len ? reg->str_pool + x : reg->str_pool;
      if (!get_svar(&p, end, &sx)) goto fail;
      ev->value = sx;
    }
  }

  if (n_funcs) {
    reg->funcs = calloc(n_funcs, sizeof *reg->funcs);
    if (!reg->funcs) goto fail;
    reg->func_count = reg->func_cap = n_funcs;
    uint32_t prev_first = 0;
    for (uint32_t i = 0; i < n_funcs; ++i) {
      AirReflectFunc *f = &reg->funcs[i];
      if (!get_uvar(&p, end, &x)) goto fail;
      f->name = x < str_len ? reg->str_pool + x : reg->str_pool;
      if (!get_uvar(&p, end, &x) || x > UINT32_MAX) goto fail;
      f->ret_type = (uint32_t)x;
      if (!get_svar(&p, end, &sx)) goto fail;
      int64_t first = (int64_t)prev_first + sx;
      if (first < 0 || first > UINT32_MAX) goto fail;
      f->first_param = (uint32_t)first;
      prev_first = f->first_param;
      if (!get_uvar(&p, end, &x) || x > UINT32_MAX) goto fail;
      f->param_count = (uint32_t)x;
      if (!get_uvar(&p, end, &x) || x > UINT32_MAX) goto fail;
      f->abi_kind = (uint32_t)x;
      f->name_hash = (f->name && *f->name) ? air_reflect_hash_name(f->name) : 0;
      uint64_t pres = 0;
      if (!get_uvar(&p, end, &pres)) goto fail;
      if (pres & REFLECT_FUNC_FLAGS) {
        if (!get_uvar(&p, end, &x) || x > UINT32_MAX) goto fail;
        f->flags = (uint32_t)x;
      }
      if (pres & REFLECT_FUNC_ADDR) {
        if (!get_uvar(&p, end, &x)) goto fail;
        f->addr = x;
      }
      if (pres & REFLECT_FUNC_NAME_HASH) {
        if (!get_uvar(&p, end, &x)) goto fail;
        f->name_hash = x;
      }
      if (f->first_param > n_params || f->param_count > n_params - f->first_param)
        f->param_count = 0;
    }
    if (!addr_index_rehash(reg, reg->func_count)) goto fail;
  }

  if (n_params) {
    reg->param_types = calloc(n_params, sizeof *reg->param_types);
    if (!reg->param_types) goto fail;
    reg->param_type_count = reg->param_type_cap = n_params;
    uint32_t prev = 0;
    for (uint32_t i = 0; i < n_params; ++i) {
      if (!get_svar(&p, end, &sx)) goto fail;
      int64_t param = (int64_t)prev + sx;
      if (param < 0 || param > UINT32_MAX) goto fail;
      reg->param_types[i] = (uint32_t)param;
      prev = reg->param_types[i];
    }
  }

  if (p != end) goto fail; /* every record byte must be consumed exactly once */
  if (n_types && !rehash_table(&reg->type_hash, &reg->type_hash_cap, n_types, 0, reg))
    goto fail;
  if (n_funcs && !rehash_table(&reg->func_hash, &reg->func_hash_cap, n_funcs, 1, reg))
    goto fail;
  return 1;

fail:
  air_reflect_free(reg);
  return 0;
}
