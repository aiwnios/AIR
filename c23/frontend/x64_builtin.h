#ifndef AIR_C23_X64_BUILTIN_H
#  define AIR_C23_X64_BUILTIN_H

#  include <string.h>
#  include "air/x64_bmi.h"
#  include "fe.h"

static inline unsigned fe_x64_bmi_isa(unsigned mode) {
  return air_x64_bmi_operation(mode) <= AIR_BMI_BEXTR ? FE_X64_BMI : FE_X64_BMI2;
}

/* The shared XMM asm lowering already knows how to allocate vector operands.
 * A fixed table describes only the approved legacy instructions: no VAES or
 * VPCLMUL feature is implied, and the control byte is always an immediate. */
typedef struct {
  const char *suffix, *assembly;
  unsigned char isa, vectors, immediate;
} FeWmmOp;
static const FeWmmOp fe_wmm_ops[] = {
  {"aesenc128","aesenc %1,%0",FE_X64_AES,2,0},
  {"aesenclast128","aesenclast %1,%0",FE_X64_AES,2,0},
  {"aesdec128","aesdec %1,%0",FE_X64_AES,2,0},
  {"aesdeclast128","aesdeclast %1,%0",FE_X64_AES,2,0},
  {"aesimc128","aesimc %0,%0",FE_X64_AES,1,0},
  {"aeskeygenassist128","aeskeygenassist %1,%0,%0",FE_X64_AES,1,1},
  {"pclmulqdq128","pclmulqdq %2,%1,%0",FE_X64_PCLMUL,2,1},
};
static inline const FeWmmOp *fe_wmm_find(const char *s) {
  if(strncmp(s,"aes",3) && strncmp(s,"pclmul",6))return NULL;
  for(size_t i=0;i<sizeof fe_wmm_ops/sizeof *fe_wmm_ops;++i)
    if(!strcmp(s,fe_wmm_ops[i].suffix))return &fe_wmm_ops[i];
  return NULL;
}

/* The *_suffix helpers expect the substring following "__builtin_ia32_". */

/* Input width in bytes; the qword spelling has an unsigned long long
 * accumulator/result while the other forms use unsigned int. */
static inline unsigned fe_x64_crc32_suffix(const char *s) {
  if (strncmp(s, "crc32", 5))
  return 0;
  s += 5;
  if (!s[0] || s[1] != 'i' || s[2])
  return 0;
  switch (s[0]) {
    case 'q' :
    return 1;
    case 'h' :
    return 2;
    case 's' :
    return 4;
    case 'd' :
    return 8;
    default :
    return 0;
  }
}
static inline unsigned fe_x64_crc32(const char *s) {
  return strncmp(s, "__builtin_ia32_", 15) ? 0 : fe_x64_crc32_suffix(s + 15);
}

typedef enum {
  FE_X64_COUNTER_NONE, FE_X64_RDPMC, FE_X64_RDTSC, FE_X64_RDTSCP
} FeX64Counter;

static inline FeX64Counter fe_x64_counter_suffix(const char *s) {
  if (s[0] != 'r' || s[1] != 'd')
  return FE_X64_COUNTER_NONE;
  s += 2;
  if (s[0] == 'p' && s[1] == 'm' && s[2] == 'c' && !s[3])
  return FE_X64_RDPMC;
  if (s[0] == 't' && s[1] == 's' && s[2] == 'c') {
    if (!s[3])
    return FE_X64_RDTSC;
    if (s[3] == 'p' && !s[4])
    return FE_X64_RDTSCP;
  }
  return FE_X64_COUNTER_NONE;
}
static inline FeX64Counter fe_x64_counter(const char *s) {
  return strncmp(s, "__builtin_ia32_", 15) ? FE_X64_COUNTER_NONE
  : fe_x64_counter_suffix(s + 15);
}

/* Low two bits are width in bytes; bit 2 selects right rotation. */
static inline unsigned fe_x64_rotate_suffix(const char *s) {
  if (s[0] != 'r' || s[1] != 'o')
  return 0;
  s += 2;
  unsigned dir;
  if (s[0] == 'l')
  dir = 0;
  else if (s[0] == 'r')
  dir = 4;
  else
  return 0;
  if (s[1] == 'q' && s[2] == 'i' && !s[3])
  return dir | 1u;
  if (s[1] == 'h' && s[2] == 'i' && !s[3])
  return dir | 2u;
  return 0;
}
static inline unsigned fe_x64_rotate(const char *s) {
  return strncmp(s, "__builtin_ia32_", 15) ? 0 : fe_x64_rotate_suffix(s + 15);
}

/* The x86-64 ABI exposes only the u64 RFLAGS spellings. */
static inline unsigned fe_x64_flags_suffix(const char *s) {
  if (s[0] == 'r')
  return !strcmp(s, "readeflags_u64") ? 1 : 0;
  if (s[0] == 'w')
  return !strcmp(s, "writeeflags_u64") ? 2 : 0;
  return 0;
}
static inline unsigned fe_x64_flags(const char *s) {
  return strncmp(s, "__builtin_ia32_", 15) ? 0 : fe_x64_flags_suffix(s + 15);
}

/* Width in bytes; bit 4 selects subtraction/borrow. GCC exposes both
 * forms even at the baseline ISA and may lower addcarryx to ordinary ADC. */
static inline unsigned fe_x64_carry_suffix(const char *s) {
  if (s[0] == 'a') {
    if (strncmp(s, "addcarryx_u", 11))
    return 0;
    s += 11;
    if (s[0] == '3' && s[1] == '2' && !s[2])
    return 4;
    if (s[0] == '6' && s[1] == '4' && !s[2])
    return 8;
    return 0;
  }
  if (s[0] == 's') {
    if (strncmp(s, "sbb_u", 5))
    return 0;
    s += 5;
    if (s[0] == '3' && s[1] == '2' && !s[2])
    return 20;
    if (s[0] == '6' && s[1] == '4' && !s[2])
    return 24;
    return 0;
  }
  return 0;
}
static inline unsigned fe_x64_carry(const char *s) {
  return strncmp(s, "__builtin_ia32_", 15) ? 0 : fe_x64_carry_suffix(s + 15);
}

/* Mode is operation:width. The spelling is part of GCC's C interface. */
static inline unsigned fe_x64_bmi_suffix(const char *s) {
  switch (s[0]) {
    case 't' :
    if (strncmp(s, "tzcnt_u", 7))
    return 0;
    s += 7;
    if (s[0] == '1' && s[1] == '6' && !s[2])
    return AIR_BMI_TZCNT * 16 + 2;
    if (s[0] == '3' && s[1] == '2' && !s[2])
    return AIR_BMI_TZCNT * 16 + 4;
    if (s[0] == '6' && s[1] == '4' && !s[2])
    return AIR_BMI_TZCNT * 16 + 8;
    return 0;
    case 'b' :
    if (!strncmp(s, "bextr_u", 7)) {
      s += 7;
      if (s[0] == '3' && s[1] == '2' && !s[2])
      return AIR_BMI_BEXTR * 16 + 4;
      if (s[0] == '6' && s[1] == '4' && !s[2])
      return AIR_BMI_BEXTR * 16 + 8;
      return 0;
    }
    if (!strncmp(s, "bzhi_", 5)) {
      s += 5;
      if (s[0] == 's' && s[1] == 'i' && !s[2])
      return AIR_BMI_BZHI * 16 + 4;
      if (s[0] == 'd' && s[1] == 'i' && !s[2])
      return AIR_BMI_BZHI * 16 + 8;
      return 0;
    }
    return 0;
    case 'p' :
    if (!strncmp(s, "pdep_", 5)) {
      s += 5;
      if (s[0] == 's' && s[1] == 'i' && !s[2])
      return AIR_BMI_PDEP * 16 + 4;
      if (s[0] == 'd' && s[1] == 'i' && !s[2])
      return AIR_BMI_PDEP * 16 + 8;
      return 0;
    }
    if (!strncmp(s, "pext_", 5)) {
      s += 5;
      if (s[0] == 's' && s[1] == 'i' && !s[2])
      return AIR_BMI_PEXT * 16 + 4;
      if (s[0] == 'd' && s[1] == 'i' && !s[2])
      return AIR_BMI_PEXT * 16 + 8;
      return 0;
    }
    return 0;
    default :
    return 0;
  }
}
static inline unsigned fe_x64_bmi(const char *s) {
  return strncmp(s, "__builtin_ia32_", 15) ? 0 : fe_x64_bmi_suffix(s + 15);
}
#endif
