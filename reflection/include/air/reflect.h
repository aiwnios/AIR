/* Unified HolyC/C23 reflection registry and .air.reflect binary section codec.
 *
 * Why a flat ID-indexed registry alongside air/scalar_storage.h:
 * AirReflectType in scalar_storage.h uses borrowed C pointers for shallow
 * validation during frontend lowering, which cannot be relocated into an ELF
 * section or queried across compilation units. AirReflectRegistry interns
 * every type, member, enum constant, and function with 1-based numeric IDs
 * and a dedicated string pool so producers (aircc, HolyC) and consumers
 * (airdb, runtime reflection) share one canonical, pointer-free wire format. */
#pragma once
#if !defined(AIR_ENABLE_REFLECTION) || !AIR_ENABLE_REFLECTION
#error "AIR reflection is opt-in; use AIR::air from an AIR_ENABLE_REFLECTION=ON build"
#endif
#include <stddef.h>
#include <stdint.h>

#include "air/scalar_storage.h"

#ifdef __cplusplus
extern "C" {
#endif

#define AIR_REFLECT_SECTION_NAME ".air.reflect"
#define AIR_REFLECT_MAGIC 0x46525241u /* "ARRF" little-endian */
#define AIR_REFLECT_FORMAT_VERSION 2u

/* 1-based type identifier; 0 is reserved for absent/unresolved types so
 * zero-initialized records never masquerade as a valid type entry. */
typedef uint32_t AirReflectTypeId;
#define AIR_REFLECT_TYPE_NONE ((AirReflectTypeId)0)

typedef enum {
  AIR_REFLECT_ABI_KIND_UNKNOWN = 0,
  AIR_REFLECT_ABI_KIND_SYSV_AMD64 = 1,
  AIR_REFLECT_ABI_KIND_HOLYC_REG = 2,
  AIR_REFLECT_ABI_KIND_AAPCS64 = 3,
  AIR_REFLECT_ABI_KIND_RISCV_LP64D = 4,
  AIR_REFLECT_ABI_KIND_S390X_ELF = 5,
  AIR_REFLECT_ABI_KIND_WIN64 = 6,
} AirReflectAbiKind;

typedef enum {
  AIR_REFLECT_MEMBER_BITFIELD = 1u << 0,
  AIR_REFLECT_MEMBER_ANONYMOUS = 1u << 1,
  AIR_REFLECT_MEMBER_FLEXIBLE = 1u << 2,
  AIR_REFLECT_MEMBER_UNSIGNED = 1u << 3,
} AirReflectMemberFlags;

typedef enum {
  AIR_REFLECT_FUNC_VARIADIC = 1u << 0,
  AIR_REFLECT_FUNC_STATIC = 1u << 1,
  AIR_REFLECT_FUNC_EXTERN = 1u << 2,
  AIR_REFLECT_FUNC_INLINE = 1u << 3,
  AIR_REFLECT_FUNC_HOLYC = 1u << 4,
} AirReflectFuncFlags;

typedef struct {
  const char *name;
  uint64_t offset;       /* byte offset of the member or bit-field storage unit */
  uint32_t byte_size;    /* storage unit size in bytes */
  uint32_t align;        /* member alignment in bytes */
  uint32_t bit_offset;   /* bit offset inside storage unit (0 for normal fields) */
  uint32_t bit_width;    /* bit width (0 for normal fields and zero-width bit-fields) */
  AirReflectTypeId type_id;
  uint32_t flags;        /* AirReflectMemberFlags */
} AirReflectMember;

typedef struct {
  const char *name;
  int64_t value;
} AirReflectEnumValue;

/* Flat, serializable type record stored in AirReflectRegistry. */
typedef struct {
  AirReflectTypeId id;
  uint64_t name_hash;
  const char *name;          /* tag/typedef/builtin name, or "" if anonymous */
  AirReflectKind kind;
  AirStorageKind storage;
  uint32_t byte_size;
  uint32_t align;
  uint32_t natural_align;
  uint32_t bits;
  uint32_t flags;            /* AIR_REFLECT_* flags from scalar_storage.h */
  AirReflectTypeId element_type;
  uint64_t count;            /* array element count or vector lane count */
  uint32_t stride;           /* array element byte stride */
  uint32_t first_member;     /* index into AirReflectRegistry.members */
  uint32_t member_count;
  uint32_t first_enum_val;   /* index into AirReflectRegistry.enum_vals */
  uint32_t enum_val_count;
  uint8_t abi_words[2];      /* SysV AMD64 eightbyte classes */
  uint8_t abi_memory;        /* non-zero when psABI forces memory passing */
  uint8_t reserved;
} AirReflectTypeEntry;

typedef struct {
  uint64_t name_hash;
  const char *name;
  AirReflectTypeId ret_type;
  uint32_t first_param;      /* index into AirReflectRegistry.param_types */
  uint32_t param_count;
  uint64_t addr;             /* static virtual address (0 if unknown/relocatable) */
  uint32_t abi_kind;         /* AirReflectAbiKind */
  uint32_t flags;            /* AirReflectFuncFlags */
} AirReflectFunc;

/* Internal open-addressing hash slot mapping 64-bit FNV-1a hashes to 1-based
 * array indices (0 = empty). */
typedef struct {
  uint64_t hash;
  uint32_t index_plus_one;
} AirReflectHashSlot;

struct AirReflectDescWalk;

typedef struct {
  AirReflectTypeEntry *types;
  size_t type_count, type_cap;

  AirReflectMember *members;
  size_t member_count, member_cap;

  AirReflectEnumValue *enum_vals;
  size_t enum_val_count, enum_val_cap;

  AirReflectFunc *funcs;
  size_t func_count, func_cap;

  AirReflectTypeId *param_types;
  size_t param_type_count, param_type_cap;

  /* Interned NUL-terminated string arena so decoded registries own all names
   * independently of the caller's ELF buffer lifetime. */
  char *str_pool;
  size_t str_len, str_cap;

  /* Open-addressed hash indexes for O(1) lookup by name or hash. */
  AirReflectHashSlot *type_hash;
  size_t type_hash_cap;
  AirReflectHashSlot *func_hash;
  size_t func_hash_cap;
  /* Function lookup by code address (hash of addr -> 1-based func index). */
  AirReflectHashSlot *addr_hash;
  size_t addr_hash_cap;
  /* Interned-string dedupe: hash slots hold string offsets + 1 into str_pool.
   * Offsets stay valid when the arena is reallocated (only pointers rebase),
   * so this index survives growth. */
  AirReflectHashSlot *str_hash;
  size_t str_hash_cap;
  size_t str_hash_count;

  /* Private descriptor-identity memo reused across registrations, so a
   * shared type graph is registered once per registry instead of once per
   * top-level type. Owned and freed by the registry (see air_reflect_free). */
  struct AirReflectDescWalk *desc_walk;
} AirReflectRegistry;

void air_reflect_init(AirReflectRegistry *reg);
void air_reflect_free(AirReflectRegistry *reg);

uint64_t air_reflect_hash_name(const char *name);
const char *air_reflect_kind_name(AirReflectKind kind);
const char *air_reflect_abi_kind_name(uint32_t abi_kind);

/* Register a type entry and return its 1-based AirReflectTypeId (0 on OOM).
 * If a named non-empty type with the same name already exists, returns the
 * existing ID only when overwrite_members is 0; callers finalizing a forward
 * declaration should update the returned entry with air_reflect_set_members. */
AirReflectTypeId air_reflect_add_type(AirReflectRegistry *reg,
                                      const char *name,
                                      AirReflectKind kind,
                                      AirStorageKind storage,
                                      uint32_t byte_size,
                                      uint32_t align,
                                      uint32_t bits,
                                      uint32_t flags);

/* Copy a resolved scalar_storage.h AirReflectType description (including
 * nested members and psABI classification) into the registry. Each descriptor
 * in this graph gets an ID, including backedges. Descriptor addresses are
 * borrowed only during this call; independent registrations stay distinct. */
AirReflectTypeId air_reflect_register_type_desc(AirReflectRegistry *reg,
                                                const char *name,
                                                const AirReflectType *desc);

/* Like the graph registration above, but do not retain descriptor identities
 * across calls. Use for temporary descriptors that can reuse heap addresses. */
AirReflectTypeId air_reflect_register_transient_type_desc(AirReflectRegistry *reg,
    const char *name, const AirReflectType *desc);

/* Append member descriptors to an existing struct/union type entry. */
int air_reflect_add_members(AirReflectRegistry *reg,
                            AirReflectTypeId type_id,
                            const AirReflectMember *members,
                            uint32_t count);

/* Append enumerator descriptors to an existing enum type entry. */
int air_reflect_add_enum_values(AirReflectRegistry *reg,
                                AirReflectTypeId type_id,
                                const AirReflectEnumValue *vals,
                                uint32_t count);

/* Register a function signature and optional address / psABI kind.
 * Returns 1-based index on success, 0 on error/OOM. */
uint32_t air_reflect_add_func(AirReflectRegistry *reg,
                              const char *name,
                              AirReflectTypeId ret_type,
                              const AirReflectTypeId *params,
                              uint32_t param_count,
                              uint64_t addr,
                              uint32_t abi_kind,
                              uint32_t flags);

/* O(1) runtime lookups by name, hash, ID, or code address. */
const AirReflectTypeEntry *air_reflect_find_type(const AirReflectRegistry *reg,
                                                 const char *name);
const AirReflectTypeEntry *air_reflect_find_type_by_id(const AirReflectRegistry *reg,
                                                       AirReflectTypeId id);
const AirReflectTypeEntry *air_reflect_find_type_by_hash(const AirReflectRegistry *reg,
                                                         uint64_t hash);
const AirReflectMember *air_reflect_find_member(const AirReflectRegistry *reg,
                                                AirReflectTypeId type_id,
                                                const char *member_name);
const AirReflectFunc *air_reflect_find_func(const AirReflectRegistry *reg,
                                            const char *name);
const AirReflectFunc *air_reflect_find_func_by_hash(const AirReflectRegistry *reg,
                                                    uint64_t hash);
const AirReflectFunc *air_reflect_find_func_by_addr(const AirReflectRegistry *reg,
                                                    uint64_t addr);

/* Compact little-endian binary codec for the `.air.reflect` ELF section.
 * encode allocates *out_buf via malloc; caller frees it.
 * decode initializes/populates reg (caller calls air_reflect_free). */
int air_reflect_encode_section(const AirReflectRegistry *reg,
                               uint8_t **out_buf,
                               size_t *out_len);
int air_reflect_decode_section(AirReflectRegistry *reg,
                               const uint8_t *buf,
                               size_t len);

#ifdef __cplusplus
}
#endif
