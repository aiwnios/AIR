#ifndef AIR_C23_X64_BUILTIN_H
#define AIR_C23_X64_BUILTIN_H

#include <string.h>
#include "air/x64_bmi.h"

/* Input width in bytes; the qword spelling has an unsigned long long
 * accumulator/result while the other forms use unsigned int. */
static inline unsigned fe_x64_crc32(const char *s){
    if(strncmp(s,"__builtin_ia32_crc32",20))return 0;
    s+=20;
    return !strcmp(s,"qi")?1:!strcmp(s,"hi")?2:!strcmp(s,"si")?4:!strcmp(s,"di")?8:0;
}
typedef enum { FE_X64_COUNTER_NONE, FE_X64_RDPMC, FE_X64_RDTSC, FE_X64_RDTSCP } FeX64Counter;
static inline FeX64Counter fe_x64_counter(const char *s){
    if(strncmp(s,"__builtin_ia32_rd",17))return FE_X64_COUNTER_NONE;
    s+=17;
    return !strcmp(s,"pmc")?FE_X64_RDPMC:!strcmp(s,"tsc")?FE_X64_RDTSC:
           !strcmp(s,"tscp")?FE_X64_RDTSCP:FE_X64_COUNTER_NONE;
}
/* Low two bits are width in bytes; bit 2 selects right rotation. */
static inline unsigned fe_x64_rotate(const char *s){
    if(strncmp(s,"__builtin_ia32_ro",17))return 0;
    s+=17;
    return !strcmp(s,"lqi")?1:!strcmp(s,"lhi")?2:!strcmp(s,"rqi")?5:!strcmp(s,"rhi")?6:0;
}
/* The x86-64 ABI exposes only the u64 RFLAGS spellings. */
static inline unsigned fe_x64_flags(const char *s){
    if(strncmp(s,"__builtin_ia32_",15))return 0;
    s+=15;
    return !strcmp(s,"readeflags_u64")?1:!strcmp(s,"writeeflags_u64")?2:0;
}
/* Width in bytes; bit 4 selects subtraction/borrow. GCC exposes both
 * forms even at the baseline ISA and may lower addcarryx to ordinary ADC. */
static inline unsigned fe_x64_carry(const char *s){
    if(strncmp(s,"__builtin_ia32_",15))return 0;
    s+=15;
    return !strcmp(s,"addcarryx_u32")?4:!strcmp(s,"addcarryx_u64")?8:
           !strcmp(s,"sbb_u32")?20:!strcmp(s,"sbb_u64")?24:0;
}
/* Mode is operation:width. The spelling is part of GCC's C interface. */
static inline unsigned fe_x64_bmi(const char *s){
    if(strncmp(s,"__builtin_ia32_",15))return 0;
    s+=15;
    static const struct { const char *name; unsigned mode; } names[]={
        {"tzcnt_u16",AIR_BMI_TZCNT*16+2},{"tzcnt_u32",AIR_BMI_TZCNT*16+4},
        {"tzcnt_u64",AIR_BMI_TZCNT*16+8},{"bextr_u32",AIR_BMI_BEXTR*16+4},
        {"bextr_u64",AIR_BMI_BEXTR*16+8},{"bzhi_si",AIR_BMI_BZHI*16+4},
        {"bzhi_di",AIR_BMI_BZHI*16+8},{"pdep_si",AIR_BMI_PDEP*16+4},
        {"pdep_di",AIR_BMI_PDEP*16+8},{"pext_si",AIR_BMI_PEXT*16+4},
        {"pext_di",AIR_BMI_PEXT*16+8},
    };
    for(size_t j=0;j<sizeof names/sizeof *names;j++)
        if(!strcmp(s,names[j].name))return names[j].mode;
    return 0;
}
#endif
