#pragma once
#include <stddef.h>
#include <stdint.h>

/* Multi-architecture target identifiers for register descriptions and
 * software-breakpoint trap encoding. */
typedef enum {
  AIRDB_ARCH_UNKNOWN = 0,
  AIRDB_ARCH_X86_64 = 1,
  AIRDB_ARCH_AARCH64 = 2,
  AIRDB_ARCH_RV64 = 3,
  AIRDB_ARCH_S390X = 4,
} AirdbArch;

#if defined(__x86_64__) || defined(_M_X64)
#define AIRDB_HOST_ARCH AIRDB_ARCH_X86_64
#elif defined(__aarch64__) || defined(_M_ARM64)
#define AIRDB_HOST_ARCH AIRDB_ARCH_AARCH64
#elif defined(__riscv) && (__riscv_xlen == 64)
#define AIRDB_HOST_ARCH AIRDB_ARCH_RV64
#elif defined(__s390x__)
#define AIRDB_HOST_ARCH AIRDB_ARCH_S390X
#else
#define AIRDB_HOST_ARCH AIRDB_ARCH_UNKNOWN
#endif

/* Software-breakpoint trap instruction bytes and rewind adjustment.
 * x86-64 INT3 advances RIP by 1 on delivery; fixed-width RISC ISAs
 * (AArch64 brk #0, RV64 ebreak) and s390x (0x0001) report either the
 * trap address or trap+size depending on kernel version. */
typedef struct {
  AirdbArch arch;
  uint8_t bytes[4];
  uint8_t size;
  uint8_t rewind_on_hit;
  const char *mnemonic;
} AirdbTrapInfo;

static inline AirdbTrapInfo airdb_arch_trap_info(AirdbArch arch) {
  switch (arch) {
    case AIRDB_ARCH_X86_64:
      return (AirdbTrapInfo){
        .arch = AIRDB_ARCH_X86_64,
        .bytes = {0xccu, 0, 0, 0},
        .size = 1,
        .rewind_on_hit = 1,
        .mnemonic = "int3",
      };
    case AIRDB_ARCH_AARCH64:
      /* AArch64 `brk #0` little-endian: 0xD4200000 */
      return (AirdbTrapInfo){
        .arch = AIRDB_ARCH_AARCH64,
        .bytes = {0x00u, 0x00u, 0x20u, 0xd4u},
        .size = 4,
        .rewind_on_hit = 0,
        .mnemonic = "brk #0",
      };
    case AIRDB_ARCH_RV64:
      /* RISC-V `ebreak` little-endian: 0x00100073 */
      return (AirdbTrapInfo){
        .arch = AIRDB_ARCH_RV64,
        .bytes = {0x73u, 0x00u, 0x10u, 0x00u},
        .size = 4,
        .rewind_on_hit = 0,
        .mnemonic = "ebreak",
      };
    case AIRDB_ARCH_S390X:
      /* s390x reserved/trap halfword big-endian: 0x0001 */
      return (AirdbTrapInfo){
        .arch = AIRDB_ARCH_S390X,
        .bytes = {0x00u, 0x01u, 0, 0},
        .size = 2,
        .rewind_on_hit = 2,
        .mnemonic = ".short 0x0001",
      };
    default:
      return (AirdbTrapInfo){.arch = AIRDB_ARCH_UNKNOWN};
  }
}

/* Raw Linux x64 integer state. This is not a frame unwind or a local map.
 * Other architectures mirror their architectural PC/SP/FP slots into
 * rip/rsp/rbp so generic REPL formatting remains uniform. */
typedef struct {
  uint64_t rip, rsp, rbp, rflags;
  uint64_t rax, rbx, rcx, rdx, rsi, rdi, r8, r9, r10, r11, r12, r13, r14, r15;
} AirdbRegisters;

typedef struct {
  const char *name;
  size_t offset;
  uint8_t size;
  int16_t dwarf_num;
} AirdbRegDesc;

static inline const AirdbRegDesc *airdb_x86_64_reg_descs(size_t *count) {
  static const AirdbRegDesc kRegs[] = {
    {"rax",    offsetof(AirdbRegisters, rax),    8,  0},
    {"rdx",    offsetof(AirdbRegisters, rdx),    8,  1},
    {"rcx",    offsetof(AirdbRegisters, rcx),    8,  2},
    {"rbx",    offsetof(AirdbRegisters, rbx),    8,  3},
    {"rsi",    offsetof(AirdbRegisters, rsi),    8,  4},
    {"rdi",    offsetof(AirdbRegisters, rdi),    8,  5},
    {"rbp",    offsetof(AirdbRegisters, rbp),    8,  6},
    {"rsp",    offsetof(AirdbRegisters, rsp),    8,  7},
    {"r8",     offsetof(AirdbRegisters, r8),     8,  8},
    {"r9",     offsetof(AirdbRegisters, r9),     8,  9},
    {"r10",    offsetof(AirdbRegisters, r10),    8, 10},
    {"r11",    offsetof(AirdbRegisters, r11),    8, 11},
    {"r12",    offsetof(AirdbRegisters, r12),    8, 12},
    {"r13",    offsetof(AirdbRegisters, r13),    8, 13},
    {"r14",    offsetof(AirdbRegisters, r14),    8, 14},
    {"r15",    offsetof(AirdbRegisters, r15),    8, 15},
    {"rip",    offsetof(AirdbRegisters, rip),    8, 16},
    {"rflags", offsetof(AirdbRegisters, rflags), 8, 49},
  };
  if (count) *count = sizeof kRegs / sizeof kRegs[0];
  return kRegs;
}

static inline const AirdbRegDesc *airdb_arch_reg_descs(AirdbArch arch, size_t *count) {
  if (arch == AIRDB_ARCH_X86_64) return airdb_x86_64_reg_descs(count);
  static const AirdbRegDesc kAArch64[] = {
    {"pc",     offsetof(AirdbRegisters, rip),    8, 32},
    {"sp",     offsetof(AirdbRegisters, rsp),    8, 31},
    {"x29",    offsetof(AirdbRegisters, rbp),    8, 29},
    {"pstate", offsetof(AirdbRegisters, rflags), 8, -1},
  };
  static const AirdbRegDesc kRv64[] = {
    {"pc", offsetof(AirdbRegisters, rip), 8, -1},
    {"sp", offsetof(AirdbRegisters, rsp), 8,  2},
    {"s0", offsetof(AirdbRegisters, rbp), 8,  8},
  };
  static const AirdbRegDesc kS390x[] = {
    {"pswa", offsetof(AirdbRegisters, rip),    8, -1},
    {"r15",  offsetof(AirdbRegisters, rsp),    8, 15},
    {"r11",  offsetof(AirdbRegisters, rbp),    8, 11},
    {"pswm", offsetof(AirdbRegisters, rflags), 8, -1},
  };
  switch (arch) {
    case AIRDB_ARCH_AARCH64:
      if (count) *count = sizeof kAArch64 / sizeof kAArch64[0];
      return kAArch64;
    case AIRDB_ARCH_RV64:
      if (count) *count = sizeof kRv64 / sizeof kRv64[0];
      return kRv64;
    case AIRDB_ARCH_S390X:
      if (count) *count = sizeof kS390x / sizeof kS390x[0];
      return kS390x;
    default:
      if (count) *count = 0;
      return NULL;
  }
}

static inline uint64_t airdb_read_reg_desc(const AirdbRegisters *regs, const AirdbRegDesc *d) {
  if (!regs || !d || d->size != 8) return 0;
  const uint8_t *p = (const uint8_t *)regs + d->offset;
  uint64_t v = 0;
  for (size_t i = 0; i < 8; ++i) v |= ((uint64_t)p[i]) << (i * 8);
  return v;
}
