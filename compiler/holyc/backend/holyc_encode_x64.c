#include "holyc_encode_x64.h"
#include "../../c23/ias/ias_x64.h"
#include "../../tools/assemblair/assemblair_ir.h"
#include <string.h>

/* Public HolyC opcode IDs are independent of the internal opcode enum. */
static const AssemblairOpcode ops[] = {
  ASSEMBLAIR_MOV, ASSEMBLAIR_ADD, ASSEMBLAIR_SUB, ASSEMBLAIR_AND,
  ASSEMBLAIR_OR, ASSEMBLAIR_XOR, ASSEMBLAIR_CMP, ASSEMBLAIR_TEST,
};
enum { BAD_ARGS=-1, NO_SPACE=-2, UNSUPPORTED=-3 };

static int64_t encode(uint8_t *dst, int64_t cap, int64_t op, int64_t width,
                      int64_t reg, uint64_t src, int is_imm) {
  if (cap<0 || (!dst && cap) || (uint64_t)op>=sizeof ops/sizeof ops[0] ||
      (width!=1 && width!=2 && width!=4 && width!=8) || (uint64_t)reg>=16 ||
      (!is_imm && src>=16)) return BAD_ARGS;
  AssemblairInsn in={.opcode=ops[op], .width=(unsigned)width, .count=2};
  in.arg[0]=(AssemblairOperand){.kind=ASSEMBLAIR_REGISTER,
                             .gpr={(unsigned)reg,(unsigned)width}};
  if (is_imm)
    in.arg[1]=(AssemblairOperand){.kind=ASSEMBLAIR_IMMEDIATE,.immediate=src};
  else
    in.arg[1]=(AssemblairOperand){.kind=ASSEMBLAIR_REGISTER,
                               .gpr={(unsigned)src,(unsigned)width}};
  AirIasX64Insn out;
  int status=air_ias_x64_encode_typed(&in,&out);
  if (status<0) return BAD_ARGS;
  if (!status || out.fixup_kind!=AIR_X64_NO_FIXUP ||
      !out.size || out.size>sizeof out.bytes) return UNSUPPORTED;
  if (!dst) return out.size;
  if (out.size>cap) return NO_SPACE;
  memcpy(dst,out.bytes,out.size);
  return out.size;
}

int64_t aiwn_holyc_x64_fixed_mem64(uint8_t *dst, int64_t cap, const char *name,
                                   int64_t store, int64_t reg, int64_t base,
                                   int index, unsigned scale, int64_t displacement) {
  if(cap<0||(!dst&&cap)||!name||(uint64_t)store>1||(uint64_t)reg>=16||
     (uint64_t)base>=16||index< -1||index>=16||index==4||
     (base==12&&index==-1)||(scale!=1&&(index<0||(scale!=2&&scale!=4&&scale!=8)))||
     displacement<INT32_MIN||displacement>INT32_MAX) return 0;
  AssemblairOpcode op;
  if(!strcmp(name,"MOV"))op=ASSEMBLAIR_MOV;
  else if(!store&&!strcmp(name,"LEA"))op=ASSEMBLAIR_LEA;
  else return 0;
  AssemblairInsn in={.opcode=op,.width=8,.count=2};
  in.arg[store]=(AssemblairOperand){.kind=ASSEMBLAIR_REGISTER,.gpr={(unsigned)reg,8}};
  in.arg[1-store]=(AssemblairOperand){.kind=ASSEMBLAIR_MEMORY,
    .memory={.base=(int)base,.index=index,.scale=scale,.displacement=displacement,
      /* Match HolyC's existing numeric Address32 policy. Only bare RSP
       * keeps its redundant disp32; an indexed RSP uses ordinary sizing. */
      .disp_width=(base==4&&index==-1)?ASSEMBLAIR_DISP32:ASSEMBLAIR_DISP_AUTO}};
  AirIasX64Insn out;
  if(air_ias_x64_encode_typed(&in,&out)!=1||out.fixup_kind!=AIR_X64_NO_FIXUP||
     !out.size||out.size>sizeof out.bytes||(dst&&out.size>cap))return 0;
  if(dst)memcpy(dst,out.bytes,out.size);
  return out.size;
}

int64_t aiwn_holyc_x64_rr(uint8_t *dst, int64_t cap, int64_t op,
                          int64_t width, int64_t reg, int64_t src) {
  return encode(dst,cap,op,width,reg,(uint64_t)src,0);
}

int64_t aiwn_holyc_x64_ri(uint8_t *dst, int64_t cap, int64_t op,
                          int64_t width, int64_t reg, uint64_t bits) {
  return encode(dst,cap,op,width,reg,bits,1);
}

int64_t aiwn_holyc_x64_branch(uint8_t *dst, int64_t cap, int64_t branch,
                             int64_t fixup[4]) {
  if (cap<0 || (!dst && cap) || !fixup || (uint64_t)branch>AIR_X64_BRANCH_CALL)
    return BAD_ARGS;
  static const AssemblairSymbol slot={.name="slot0"};
  AirIasX64Insn out;
  /* AIR's branch relocation is PLT32 for object sinks. This consumer
   * resolves its own local target and never asks for a PLT entry. */
  if (air_ias_x64_encode_symbol_branch(&slot,(unsigned)branch,true,&out)!=1 ||
      out.fixup_kind!=AIR_X64_PLT32 || strcmp(out.symbol,"slot0") ||
      !out.size || out.size>sizeof out.bytes || out.reloc_offset>=out.size ||
      out.size-out.reloc_offset!=4 || out.addend!=-4) return UNSUPPORTED;
  if (dst && out.size>cap) return NO_SPACE;
  if (dst) memcpy(dst,out.bytes,out.size);
  fixup[0]=out.reloc_offset;
  fixup[1]=out.size-out.reloc_offset;
  fixup[2]=1;
  fixup[3]=out.addend;
  return out.size;
}

int64_t aiwn_holyc_x64_rip_mem(uint8_t *dst, int64_t cap, int64_t form,
                               int64_t width, uint64_t arg, int64_t fixup[4]) {
  if (cap<0 || (!dst && cap) || !fixup || (uint64_t)form>AIWN_X64_RIP_STORE_IMM ||
      (width!=1 && width!=2 && width!=4 && width!=8) ||
      (form==AIWN_X64_RIP_LEA && width==1) ||
      (form!=AIWN_X64_RIP_STORE_IMM && arg>=16)) return BAD_ARGS;
  AssemblairOperand mem={.kind=ASSEMBLAIR_MEMORY,
    .memory={.base=-1,.index=-1,.scale=1,.displacement=0,
             .disp_width=ASSEMBLAIR_DISP_AUTO,.rip_relative=true,
             .rip_symbol="slot0"}};
  AssemblairInsn in={.width=(unsigned)width,.count=2};
  switch (form) {
  case AIWN_X64_RIP_LEA:
    in.opcode=ASSEMBLAIR_LEA;
    in.arg[0]=(AssemblairOperand){.kind=ASSEMBLAIR_REGISTER,
      .gpr={(unsigned)arg,(unsigned)width}};
    in.arg[1]=mem;
    break;
  case AIWN_X64_RIP_LOAD:
    in.opcode=ASSEMBLAIR_MOV;
    in.arg[0]=(AssemblairOperand){.kind=ASSEMBLAIR_REGISTER,
      .gpr={(unsigned)arg,(unsigned)width}};
    in.arg[1]=mem;
    break;
  case AIWN_X64_RIP_STORE_REG:
    in.opcode=ASSEMBLAIR_MOV;
    in.arg[0]=mem;
    in.arg[1]=(AssemblairOperand){.kind=ASSEMBLAIR_REGISTER,
      .gpr={(unsigned)arg,(unsigned)width}};
    break;
  case AIWN_X64_RIP_STORE_IMM:
    in.opcode=ASSEMBLAIR_MOV;
    in.arg[0]=mem;
    in.arg[1]=(AssemblairOperand){.kind=ASSEMBLAIR_IMMEDIATE,.immediate=arg};
    break;
  default:
    return BAD_ARGS;
  }
  AirIasX64Insn out;
  int status=air_ias_x64_encode_typed(&in,&out);
  if (status<0) return BAD_ARGS;
  if (status!=1 || out.fixup_kind!=AIR_X64_PC32 || strcmp(out.symbol,"slot0") ||
      out.size<4 || out.size>sizeof out.bytes || out.reloc_offset>out.size-4 ||
      out.addend!=-(long long)(out.size-out.reloc_offset)) return UNSUPPORTED;
  if (dst && out.size>cap) return NO_SPACE;
  if (dst) memcpy(dst,out.bytes,out.size);
  fixup[0]=out.reloc_offset;
  fixup[1]=4;
  fixup[2]=1;
  fixup[3]=out.addend;
  return out.size;
}
