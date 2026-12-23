#ifndef AIR_C23_LTO_BACKEND_OPTIONS_H
#define AIR_C23_LTO_BACKEND_OPTIONS_H
#include "cir.h"

/* Stable outer wrapper; raw CIR v1/v2 keep their independent formats. A
 * pointer, host struct, or command-line argument is never written to disk. */
#define AIR_LTO_OPTION_BYTES 24u
static const unsigned char air_lto_options_magic[8]={'A','I','R','O','P','T',1,0};
#define AIR_LTO_BACKEND_FLAGS(X) \
    X(0, frame_pointer) X(1, no_sse) X(2, no_x87) X(3, verbose_asm) \
    X(4, kernel_stack8) X(5, skip_rax_setup) X(6, async_unwind) \
    X(7, sibling_calls) X(8, forward_local_stores) X(9, prefer_c_fallthrough) \
    X(10, function_sections) X(11, data_sections) X(12, shared_ssa) \
    X(13, leaf_ssa) X(14, shared_licm) X(15, scalar_mem2reg) X(16, scoped_mem2reg)
#define AIR_LTO_BACKEND_ADDITIVE ((UINT32_C(1)<<0)|(UINT32_C(1)<<6))

static uint32_t air_lto_backend_flags(const CirOptions *o) {
    uint32_t mask=0;
#define STORE_FLAG(bit,field) if(o->field)mask|=UINT32_C(1)<<(bit);
    AIR_LTO_BACKEND_FLAGS(STORE_FLAG)
#undef STORE_FLAG
    return mask;
}
static void air_lto_set_backend_flags(CirOptions *o,uint32_t flags) {
#define LOAD_FLAG(bit,field) o->field=(flags&(UINT32_C(1)<<(bit)))!=0;
    AIR_LTO_BACKEND_FLAGS(LOAD_FLAG)
#undef LOAD_FLAG
}
static uint32_t air_lto_opt_read32(const unsigned char *p) {
    return (uint32_t)p[0]|(uint32_t)p[1]<<8|(uint32_t)p[2]<<16|(uint32_t)p[3]<<24;
}
static void air_lto_opt_write32(unsigned char *p,uint32_t n) {
    for(unsigned i=0;i<4;i++)p[i]=(unsigned char)(n>>(8*i));
}
static bool air_lto_options_write(FILE *dst,const CirOptions *o) {
    unsigned char wire[AIR_LTO_OPTION_BYTES]={0};
    memcpy(wire,air_lto_options_magic,sizeof air_lto_options_magic);
    air_lto_opt_write32(wire+8,air_lto_backend_flags(o));
    wire[12]=o->schedule==CIR_SCHEDULE_FAST?0:o->schedule==CIR_SCHEDULE_FULL?1:2;
    air_lto_opt_write32(wire+16,o->fn_align_log2);
    air_lto_opt_write32(wire+20,o->warn_frame_gt);
    return fwrite(wire,1,sizeof wire,dst)==sizeof wire;
}
static bool air_lto_options_read(const unsigned char *wire,size_t len,CirOptions *o) {
    if(len<AIR_LTO_OPTION_BYTES||memcmp(wire,air_lto_options_magic,sizeof air_lto_options_magic)||
       wire[12]>2||wire[13]||wire[14]||wire[15])return false;
    uint32_t flags=air_lto_opt_read32(wire+8),align=air_lto_opt_read32(wire+16);
    if((flags&~UINT32_C(0x1ffff))||(flags&((UINT32_C(1)<<4)|(UINT32_C(3)<<10)))||
       ((flags&(UINT32_C(1)<<5))&&!(flags&(UINT32_C(1)<<1)))||align>32u)return false;
    *o=(CirOptions){.code_model=CIR_PIC,
      .schedule=wire[12]==0?CIR_SCHEDULE_FAST:wire[12]==1?CIR_SCHEDULE_FULL:CIR_SCHEDULE_EGRAPH,
      .fn_align_log2=align,.warn_frame_gt=air_lto_opt_read32(wire+20)};
    air_lto_set_backend_flags(o,flags);
    return true;
}
/* Full emits one object. Keep every unit's requirements, never silently
 * choose one of two incompatible backend modes. Frames/unwind are additive. */
static bool air_lto_options_join(CirOptions *into,const CirOptions *peer) {
    if(into->schedule!=peer->schedule||into->fn_align_log2!=peer->fn_align_log2||
       into->warn_frame_gt!=peer->warn_frame_gt)return false;
    uint32_t a=air_lto_backend_flags(into),b=air_lto_backend_flags(peer);
    if((a^b)&~AIR_LTO_BACKEND_ADDITIVE)return false;
    air_lto_set_backend_flags(into,a|b);
    return true;
}
#undef AIR_LTO_BACKEND_FLAGS
#endif
