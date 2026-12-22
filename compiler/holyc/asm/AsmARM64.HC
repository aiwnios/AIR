#include"ArmImmTab.HC";

class CToFill:CQue {
  CHashExport *h;
};
class CARMAddrMode {
  U64 imm;
  I64 local_cb_fixup; //Exact local compare-branch fixup; same size as the unused label pointer.
  CAsmUndefHash *local_asm_undef_hash;
  CAsmUndefHash *glbl_asm_undef_hash;
  I64 (*machine_code)();
};

class CAsmPatch:CQue  {
  I64 args[16];
  CARMAddrMode imodes[16];  
  CArm64Opc *opcode;
  I64 addr,sz;
};
U0 AddBytesToBuf(U8 **_buf,I64 *len,I64 cnt,U8 *bytes) {
  U8 *buf2,*buf=*_buf;
  if(MSize(buf)<*len+cnt+16) {
    buf2=MAlloc(*len+64+cnt);
    MemCpy(buf2,buf,*len);
    Free(buf);
    buf=buf2;
  }
  MemCpy(buf+*len,bytes,cnt);
  *len+=cnt;
  *_buf=buf;
}

I64 Val2ImmSImmR(I64 val,I64 width=64) {
  I64 idx=5334;
  I64 mask=-1;
  if(width<64)
    mask=1<<width-1;
  while((idx-=2)>=0) {
    if(arm_imm_table[idx]&mask==val)
      break;
  }
  if(idx<0)
    return -1;
  return arm_imm_table[idx+1];
}
I64 Arm64SetValue(CArm64Opc *opc,U32 inst,I64 which,I64 value,I64 occ=1) {
  I64 ret=inst;
  I64 o;
  I64 off;
  for(o=0;o!=16;o++) {
    if(opc->operands[o].type==which) {
      if(!--occ) {
        if(opc->operands[o].offset)
	  off=opc->operands[o].offset;
        else
	  off=0;
        switch(which) {
	  case ARM64_OP_IMM9:
	    value&=1<<9-1;
	    break;
	  case ARM64_OP_IMM7:
	    value&=1<<7-1;
	    break;
	  case ARM64_OP_IMM19:
	    value&=1<<19-1;
	    break;
	  case ARM64_OP_REG:
	    value&=1<<5-1;
	    break;
	  case ARM64_OP_B5:
bt:
	    if(value)
	      Bts(&ret,off);
	    else
	      Btr(&ret,off);
	    goto fin;
	  case ARM64_OP_B40:
	    value&=0b1111;
	    break;
	  case ARM64_OP_IMM14:
	    value&=1<<14-1;
	    break;
	  case ARM64_OP_COND:
	    value&=0b1111;
	    break;
	  case ARM64_OP_R:
	  case ARM64_OP_IMM26:
	    value&=1<<26-1;
	    break;
	  case ARM64_OP_IMMLO:
	    value&=1<<2-1;
	    break;
	  case ARM64_OP_IMMHI:
	    value&=1<<19-1;
	    break;
	  case ARM64_OP_IMMS:
	  case ARM64_OP_IMMR:
	  case ARM64_OP_OPTION:
	  case ARM64_OP_SHIFT:
	    value&=0b11;
	    break;
	  case ARM64_OP_S:
	    goto bt;
	  case ARM64_OP_IMM5:
	    value&=1<<5-1;
	    break;
	  case ARM64_OP_NZCV:
	  case ARM64_OP_IMM4:
	    value&=1<<4-1;
	    break;
	  case ARM64_OP_Q:
	  case ARM64_OP_IMM16:
	    value&=1<<16-1;
	    break;
	  case ARM64_OP_IMM12:
	    value&=1<<12-1;
	    break;
        }
        ret|=value<<off;
      }
    }
  }
fin:;
  return ret;
}

// The generated guest row supplies field layout, so check the exact layout before
// using a canonical encoder. Register 31 keeps the selected row's SP/ZR
// meaning; this code does not reinterpret or reparse any operand.
Bool Arm64SharedFields(CArm64Opc *opc,Bool three_regs,I64 imm_kind=ARM64_OP_IMM12) {
  I64 n,regs=0,imms=0,t,off,want;
  for(n=0;n<16;n++) {
    t=opc->operands[n].type;
    if(!t) break;
    off=opc->operands[n].offset;
    if(t==ARM64_OP_REG) {
      want=0;
      if(three_regs) {
        if(regs==0) want=16;
        if(regs==1) want=5;
        if(regs>=3) return FALSE;
      } else {
        if(regs==0) want=5;
        if(regs>=2) return FALSE;
      }
      if(want!=off) return FALSE;
      regs++;
    } else if(t==imm_kind) {
      want=10;
      if(imm_kind==ARM64_OP_IMM9) want=12;
      if(three_regs||off!=want||imms++) return FALSE;
    }
  }
  if(three_regs) return regs==3;
  return regs==2 && imms==1;
}

Bool Arm64LocalCBLayout(CArm64Opc *opc) {
  return 6<=opc->num<=9 && opc->mask==0xFF000000 && !(opc->value&0x00FFFFFF) &&
         opc->operands[0].type==ARM64_OP_IMM19 && opc->operands[0].offset==5 &&
         opc->operands[1].type==ARM64_OP_REG && !opc->operands[1].offset &&
         !opc->operands[2].type;
}

U32 *AsmOpc(CArm64Opc *opc,U32 *ptr,I64 shmod,I64 *argv) {
  U32 ret=opc->value;
  I64 mul=1;
  switch(opc->num) {
    case 6 ... 9:
      if(Arm64LocalCBLayout(opc)) {
        ret=__HC_AsmArmCB19(ret,argv[0],argv[1]);
        break;
      }
      ret=Arm64SetValue(opc,ret,ARM64_OP_REG,argv[0]);
      ret=Arm64SetValue(opc,ret,ARM64_OP_IMM19,argv[1]);
      break;
    case 11 ... 12:
      ret=Arm64SetValue(opc,ret,ARM64_OP_REG,argv[0]);
      ret=Arm64SetValue(opc,ret,ARM64_OP_B5,argv[1]>>5);
      ret=Arm64SetValue(opc,ret,ARM64_OP_B40,argv[1]&(1<<5-1));
      ret=Arm64SetValue(opc,ret,ARM64_OP_IMM14,argv[2]);
      break;
    case 14:
      // Use the canonical packer only for the exact generated B_cond row.
      // Keep the existing guest byte-to-word conversion and truncation.
      if(opc->mask==0xFF000010 && !(ret&0x00FFFFEF) &&
          opc->operands[0].type==ARM64_OP_IMM19 && opc->operands[0].offset==5 &&
          opc->operands[1].type==ARM64_OP_COND && !opc->operands[1].offset &&
          !opc->operands[2].type) {
        ret=__HC_AsmArmCond19(ret,argv[0],argv[1]>>2);
        break;
      }
      ret=Arm64SetValue(opc,ret,ARM64_OP_COND,argv[0]);
      ret=Arm64SetValue(opc,ret,ARM64_OP_IMM19,argv[1]>>2);
      break;
    case 16 ... 23:
      ret=Arm64SetValue(opc,ret,ARM64_OP_IMM16,argv[0]);
      break;
    case 26:
      ret|=argv[0]<<5&127;
      break;
    case 1420:
      break;
    case 36 ... 40:
      // BR/BLR/RET contain only Rn in bits 9:5. Keep the existing X31
      // fallback and the distinct ERET/DRPS rows on the legacy route.
      if(36<=opc->num<=38 && 0<=argv[0]<=30 &&
          opc->mask==0xFFFFFC1F && !(ret&0x3E0) &&
          opc->operands[0].type==ARM64_OP_REG && opc->operands[0].offset==5 &&
          !opc->operands[1].type) {
        ret=__HC_AsmArmR(ret,0,argv[0],0);
        break;
      }
      ret=Arm64SetValue(opc,ret,ARM64_OP_REG,argv[0]);
      break;
    case 41 ... 43:
      // The selected generated B/BL row must have exactly the canonical
      // imm26 field. The parser and JIT fixup already supply word units.
      if(42<=opc->num<=43 && opc->mask==0xFC000000 && !(ret&0x03FFFFFF) &&
          opc->operands[0].type==ARM64_OP_IMM26 && !opc->operands[0].offset &&
          !opc->operands[1].type) {
        ret=__HC_AsmArmBranch26(ret,argv[0]);
        break;
      }
      ret=Arm64SetValue(opc,ret,ARM64_OP_IMM26,argv[0]);
      break;
    case 46 ... 77:
      ret=Arm64SetValue(opc,ret,ARM64_OP_REG,argv[0],1);
      ret=Arm64SetValue(opc,ret,ARM64_OP_REG,argv[1],2);
      ret=Arm64SetValue(opc,ret,ARM64_OP_REG,argv[2],3);
      ret=Arm64SetValue(opc,ret,ARM64_OP_REG,argv[3],4);
      break;
    case 79 ... 85:
      ret=Arm64SetValue(opc,ret,ARM64_OP_REG,argv[0]);
      ret=Arm64SetValue(opc,ret,ARM64_OP_IMM19,argv[1]);
      break;
    case 87 ... 88:
    case 89 ... 90:
      ret=Arm64SetValue(opc,ret,ARM64_OP_REG,argv[0],3);
      ret=Arm64SetValue(opc,ret,ARM64_OP_REG,argv[1],1);
      ret=Arm64SetValue(opc,ret,ARM64_OP_REG,argv[2],2);
      ret=Arm64SetValue(opc,ret,ARM64_OP_IMM7,argv[3]/4);
      break;
    case 91 ... 94:
      ret=Arm64SetValue(opc,ret,ARM64_OP_REG,argv[0],3);
      ret=Arm64SetValue(opc,ret,ARM64_OP_REG,argv[1],1);
      ret=Arm64SetValue(opc,ret,ARM64_OP_REG,argv[2],2);
      ret=Arm64SetValue(opc,ret,ARM64_OP_IMM7,argv[3]/8);
      break;
    case 95 ... 96:
      ret=Arm64SetValue(opc,ret,ARM64_OP_REG,argv[0],3);
      ret=Arm64SetValue(opc,ret,ARM64_OP_REG,argv[1],1);
      ret=Arm64SetValue(opc,ret,ARM64_OP_REG,argv[2],2);
      ret=Arm64SetValue(opc,ret,ARM64_OP_IMM7,argv[3]/16);
      break;
    case 98 ... 102:
      ret=Arm64SetValue(opc,ret,ARM64_OP_REG,argv[0],3);
      ret=Arm64SetValue(opc,ret,ARM64_OP_REG,argv[1],1);
      ret=Arm64SetValue(opc,ret,ARM64_OP_REG,argv[2],2);
      ret=Arm64SetValue(opc,ret,ARM64_OP_IMM7,argv[3]/4);
      break;
    case 103 ... 106:
      ret=Arm64SetValue(opc,ret,ARM64_OP_REG,argv[0],3);
      ret=Arm64SetValue(opc,ret,ARM64_OP_REG,argv[1],1);
      ret=Arm64SetValue(opc,ret,ARM64_OP_REG,argv[2],2);
      ret=Arm64SetValue(opc,ret,ARM64_OP_IMM7,argv[3]/8);
      break;
    case 107 ... 108:
      ret=Arm64SetValue(opc,ret,ARM64_OP_REG,argv[0],3);
      ret=Arm64SetValue(opc,ret,ARM64_OP_REG,argv[1],1);
      ret=Arm64SetValue(opc,ret,ARM64_OP_REG,argv[2],2);
      ret=Arm64SetValue(opc,ret,ARM64_OP_IMM7,argv[3]/16);
      break;
    case 110 ... 114:
      ret=Arm64SetValue(opc,ret,ARM64_OP_REG,argv[0],3);
      ret=Arm64SetValue(opc,ret,ARM64_OP_REG,argv[1],1);
      ret=Arm64SetValue(opc,ret,ARM64_OP_REG,argv[2],2);
      ret=Arm64SetValue(opc,ret,ARM64_OP_IMM7,argv[3]/4);
      break;
    case 115 ... 118:
      ret=Arm64SetValue(opc,ret,ARM64_OP_REG,argv[0],3);
      ret=Arm64SetValue(opc,ret,ARM64_OP_REG,argv[1],1);
      ret=Arm64SetValue(opc,ret,ARM64_OP_REG,argv[2],2);
      ret=Arm64SetValue(opc,ret,ARM64_OP_IMM7,argv[3]/8);
      break;
    case 119 ... 120:
      ret=Arm64SetValue(opc,ret,ARM64_OP_REG,argv[0],3);
      ret=Arm64SetValue(opc,ret,ARM64_OP_REG,argv[1],1);
      ret=Arm64SetValue(opc,ret,ARM64_OP_REG,argv[2],2);
      ret=Arm64SetValue(opc,ret,ARM64_OP_IMM7,argv[3]/16);
      break;
    case 122 ... 126:
      ret=Arm64SetValue(opc,ret,ARM64_OP_REG,argv[0],3);
      ret=Arm64SetValue(opc,ret,ARM64_OP_REG,argv[1],1);
      ret=Arm64SetValue(opc,ret,ARM64_OP_REG,argv[2],2);
      ret=Arm64SetValue(opc,ret,ARM64_OP_IMM7,argv[3]/4);
      break;
    case 127 ... 130:
      ret=Arm64SetValue(opc,ret,ARM64_OP_REG,argv[0],3);
      ret=Arm64SetValue(opc,ret,ARM64_OP_REG,argv[1],1);
      ret=Arm64SetValue(opc,ret,ARM64_OP_REG,argv[2],2);
      ret=Arm64SetValue(opc,ret,ARM64_OP_IMM7,argv[3]/8);
      break;
    case 131 ... 132:
      ret=Arm64SetValue(opc,ret,ARM64_OP_REG,argv[0],3);
      ret=Arm64SetValue(opc,ret,ARM64_OP_REG,argv[1],1);
      ret=Arm64SetValue(opc,ret,ARM64_OP_REG,argv[2],2);
      ret=Arm64SetValue(opc,ret,ARM64_OP_IMM7,argv[3]/16);
      break;
    case 134 ... 157:
      ret=Arm64SetValue(opc,ret,ARM64_OP_REG,argv[0],2);
      ret=Arm64SetValue(opc,ret,ARM64_OP_REG,argv[1],1);
      ret=Arm64SetValue(opc,ret,ARM64_OP_IMM9,argv[2]/8);
      break;
    case 158 ... 181:
    case 183 ... 219:
      // Pre/post-index and unprivileged loads/stores encode byte offsets.
      // Keep old truncation for inputs outside the architectural range.
      if(-256<=argv[2]<=255 && Arm64SharedFields(opc,FALSE,ARM64_OP_IMM9)) {
        ret=__HC_AsmArmI9(ret,argv[0],argv[1],argv[2]);
        break;
      }
      ret=Arm64SetValue(opc,ret,ARM64_OP_REG,argv[0],2);
      ret=Arm64SetValue(opc,ret,ARM64_OP_REG,argv[1],1);
      ret=Arm64SetValue(opc,ret,ARM64_OP_IMM9,argv[2]);
      break;
    case 220 ... 245:
      if(argv[4]) {
        switch(opc->num) {
	  case 220 ... 226:
	    mul=1;
	    break;
	  case 227 ... 228:
	    mul=16;
	    break;
	  case 229 ... 234:
	    mul=2;
	    break;
	  case 235 ... 239:
	    mul=4;
	    break;
	  case 240 ... 245:
	    mul=8;
	    break;
        }
        if(argv[4]!=mul)
	  return NULL;
      }
      // Scalar W/X LDR/STR and LDRSW with an X offset. The selected CSV
      // row still owns Rt width and register 31 (SP in Rn, ZR in Rt/Rm).
      // Keep other extensions and vector/byte/halfword rows on the old path.
      if((235<=opc->num<=237 || 240<=opc->num<=241)
          && (argv[3]==0b011 || argv[3]==0b111) && Arm64SharedFields(opc,TRUE)) {
        ret=__HC_AsmArmRegOffset(ret,argv[0],argv[1],argv[2],argv[3],!!argv[4]);
        break;
      }
      ret=Arm64SetValue(opc,ret,ARM64_OP_REG,argv[0],2);
      ret=Arm64SetValue(opc,ret,ARM64_OP_REG,argv[1],3);
      ret=Arm64SetValue(opc,ret,ARM64_OP_REG,argv[2],1);
      ret|=(argv[3]&0b111)<<13;
      if(argv[4]) ret|=1<<12;
      break;
    start:
      case 246 ... 251:
        mul=1;
        break;
      case 252 ... 253:
        mul=16;
        break;
      case 254 ... 259:
        mul=2;
        break;
      case 260 ... 264:
        mul=4;
        break;
      case 265 ... 269:
        mul=8;
        break;
    end:
      // Scalar byte/halfword and signed word loads have the same generated
      // Rt/Rn/imm12 layout as the existing W/X LDR/STR rows. Preserve the
      // selected width, byte scale and legacy offset truncation. SIMD and
      // prefetch rows still use their original path.
      if((246<=opc->num<=249 || 254<=opc->num<=257 ||
          260<=opc->num<=262 || 265<=opc->num<=266) &&
          opc->mask==0xFFC00000 && !(ret&0x003FFFFF) && Arm64SharedFields(opc,FALSE)) {
        ret=__HC_AsmArmI12(ret,argv[0],argv[1],argv[2]/mul);
        break;
      }
      ret=Arm64SetValue(opc,ret,ARM64_OP_REG,argv[0],2);
      ret=Arm64SetValue(opc,ret,ARM64_OP_REG,argv[1],1);
      ret=Arm64SetValue(opc,ret,ARM64_OP_IMM12,argv[2]/mul);
      break;
    case 272:
      argv[1]-=ToI64(ptr);
      ret=Arm64SetValue(opc,ret,ARM64_OP_REG,argv[0],1);
      ret=Arm64SetValue(opc,ret,ARM64_OP_IMMLO,argv[1]);
      ret=Arm64SetValue(opc,ret,ARM64_OP_IMMHI,argv[1]>>2);
      break;
    case 273:
      argv[1]-=ToI64(ptr);
      argv[1]>>=12;
      ret=Arm64SetValue(opc,ret,ARM64_OP_REG,argv[0],1);
      ret=Arm64SetValue(opc,ret,ARM64_OP_IMMLO,argv[1]);
      ret=Arm64SetValue(opc,ret,ARM64_OP_IMMHI,argv[1]>>2);
      break;
    case 275 ... 282:
      if(Arm64SharedFields(opc,FALSE)) {
        ret=__HC_AsmArmI12(ret,argv[0],argv[1],argv[2]);
        break;
      }
      ret=Arm64SetValue(opc,ret,ARM64_OP_REG,argv[0],2);
      ret=Arm64SetValue(opc,ret,ARM64_OP_REG,argv[1],1);
      ret=Arm64SetValue(opc,ret,ARM64_OP_IMM12,argv[2]);
      break;
    case 284 ... 287:
      // W logical instructions reserve N=1. The historical table query
      // also serves the old bitfield paths and is not changed here.
      I64 field=__HC_AsmArmWLogical(argv[2]);
      if(field<0) return NULL;
      ret|=field;
      ret=Arm64SetValue(opc,ret,ARM64_OP_REG,argv[0],2);
      ret=Arm64SetValue(opc,ret,ARM64_OP_REG,argv[1],1);
      break;
    case 288 ... 291:
      ret|=Val2ImmSImmR(argv[2]);
      if(0>Val2ImmSImmR(argv[2],32))
        return NULL;
      ret=Arm64SetValue(opc,ret,ARM64_OP_REG,argv[0],2);
      ret=Arm64SetValue(opc,ret,ARM64_OP_REG,argv[1],1);
      break;

    case 293 ... 298:
      // The exact generated MOVZ/MOVK rows have Rd and imm16; the CSV's
      // two "-" cells are the architectural halfword selector. The old
      // setter never used the already parsed LSL bit count in argv[2].
      if((294<=opc->num<=295 || 297<=opc->num<=298) &&
          opc->mask==0xFF800000 && !(ret&0x007FFFFF) &&
          ((opc->specific=='W' && !(ret&0x80000000)) ||
           (opc->specific=='X' && (ret&0x80000000))) &&
          opc->operands[0].type==ARM64_OP_IMM16 && opc->operands[0].offset==5 &&
          opc->operands[1].type==ARM64_OP_REG && !opc->operands[1].offset &&
          !opc->operands[2].type) {
        I64 wide_slots=2,wide_shift=argv[2],wide_halfword;
        if(opc->specific=='X') wide_slots=4;
        if(wide_shift<0) return NULL;
        // The native disassembler prints the raw halfword selector.
        // Accept that established spelling as well as an LSL bit count.
        if(wide_shift<wide_slots)
          wide_halfword=wide_shift;
        else if(wide_shift<16*wide_slots && !(wide_shift%16))
          wide_halfword=wide_shift/16;
        else
          return NULL;
        ret=__HC_AsmArmWide16(ret,argv[0],argv[1],wide_halfword);
        break;
      }
      ret=Arm64SetValue(opc,ret,ARM64_OP_REG,argv[0],1);
      ret=Arm64SetValue(opc,ret,ARM64_OP_IMM16,argv[1],1);
      break;
    case 300 ... 302:
      ret|=Val2ImmSImmR(argv[2],32);
      if(0>Val2ImmSImmR(argv[2],32))
        return NULL;
      ret=Arm64SetValue(opc,ret,ARM64_OP_REG,argv[0],2);
      ret=Arm64SetValue(opc,ret,ARM64_OP_REG,argv[1],1);
      break;
    case 303 ... 305:
      ret|=Val2ImmSImmR(argv[2]);
      if(0>Val2ImmSImmR(argv[2]))
        return NULL;
      ret=Arm64SetValue(opc,ret,ARM64_OP_REG,argv[0],2);
      ret=Arm64SetValue(opc,ret,ARM64_OP_REG,argv[1],1);
      break;
    case 307 ... 308:
      ret=Arm64SetValue(opc,ret,ARM64_OP_REG,argv[0],3);
      ret=Arm64SetValue(opc,ret,ARM64_OP_REG,argv[1],2);
      ret=Arm64SetValue(opc,ret,ARM64_OP_REG,argv[2],1);
      break;
    case 310 ... 318:
    case 319 ... 326:
    case 328 ... 331:
    case 332 ... 335:
      if(!shmod && !argv[3] && !argv[4] && Arm64SharedFields(opc,TRUE)) {
        ret=__HC_AsmArmR(ret,argv[0],argv[1],argv[2]);
        break;
      }
      // Restrict the shared path to real scalar shifted rows with empty
      // operand fields; the logical inversion bit is part of the opcode.
      Bool logical=311<=opc->num<=326;
      I64 width=32,specific='W',max_shift=2;
      U32 major=0x0B000000,fields=0x00FFFFFF;
      if(ret&0x80000000) {
        width=64;
        specific='X';
      }
      if(logical) {
        major=0x0A000000;
        fields=0x00DFFFFF;
        max_shift=3;
      }
      if((logical || 328<=opc->num<=335) && opc->specific==specific &&
          (ret&0x1F000000)==major && !(ret&fields) && Arm64SharedFields(opc,TRUE)) {
        // The parser already holds the shift kind and amount separately.
        // Shifted arithmetic reserves ROR; W rows reserve amount bit 5.
        if(argv[3]<0 || argv[3]>max_shift || argv[4]<0 || argv[4]>=width)
          return NULL;
        ret=__HC_AsmArmShiftReg(ret,argv[0],argv[1],argv[2],argv[3],argv[4]);
        break;
      }
      ret=Arm64SetValue(opc,ret,ARM64_OP_REG,argv[0],3);
      ret=Arm64SetValue(opc,ret,ARM64_OP_REG,argv[1],2);
      ret=Arm64SetValue(opc,ret,ARM64_OP_REG,argv[2],1);
      ret=Arm64SetValue(opc,ret,ARM64_OP_SHIFT,shmod,1);
      ret|=argv[3]&(1<<6-1);
      break;
    case 337 ... 344:
      ret=Arm64SetValue(opc,ret,ARM64_OP_REG,argv[0],3);
      ret=Arm64SetValue(opc,ret,ARM64_OP_REG,argv[1],2);
      ret=Arm64SetValue(opc,ret,ARM64_OP_REG,argv[2],1);
      ret=Arm64SetValue(opc,ret,ARM64_OP_OPTION,shmod,1);
      break;
    case 346 ... 353:
      ret=Arm64SetValue(opc,ret,ARM64_OP_REG,argv[0],3);
      ret=Arm64SetValue(opc,ret,ARM64_OP_REG,argv[1],2);
      ret=Arm64SetValue(opc,ret,ARM64_OP_REG,argv[2],1);
      break;
//TODO conditional compare
    case 364 ... 372:
      ret=Arm64SetValue(opc,ret,ARM64_OP_COND,argv[0],1);
      ret=Arm64SetValue(opc,ret,ARM64_OP_REG,argv[1],3);
      ret=Arm64SetValue(opc,ret,ARM64_OP_REG,argv[2],2);
      ret=Arm64SetValue(opc,ret,ARM64_OP_REG,argv[3],1);
      break;
    case 374 ... 383:
      ret=Arm64SetValue(opc,ret,ARM64_OP_REG,argv[0],4);
      ret=Arm64SetValue(opc,ret,ARM64_OP_REG,argv[1],3);
      ret=Arm64SetValue(opc,ret,ARM64_OP_REG,argv[2],1);
      ret=Arm64SetValue(opc,ret,ARM64_OP_REG,argv[3],2);
      break;
    case 385 ... 404:
      ret=Arm64SetValue(opc,ret,ARM64_OP_REG,argv[0],3);
      ret=Arm64SetValue(opc,ret,ARM64_OP_REG,argv[1],2);
      ret=Arm64SetValue(opc,ret,ARM64_OP_REG,argv[2],1);
      break;
    case 406 ... 434:
      ret=Arm64SetValue(opc,ret,ARM64_OP_REG,argv[0],2);
      ret=Arm64SetValue(opc,ret,ARM64_OP_REG,argv[1],1);
      break;
    case 441 ... 458:
      ret=Arm64SetValue(opc,ret,ARM64_OP_REG,argv[0],3);
      ret=Arm64SetValue(opc,ret,ARM64_OP_REG,argv[1],2);
      ret=Arm64SetValue(opc,ret,ARM64_OP_REG,argv[2],1);
      break;
    case 460 ... 461:
      ret=Arm64SetValue(opc,ret,ARM64_OP_REG,argv[0],3);
      ret=Arm64SetValue(opc,ret,ARM64_OP_REG,argv[1],2);
      ret=Arm64SetValue(opc,ret,ARM64_OP_REG,argv[2],1);
      ret=Arm64SetValue(opc,ret,ARM64_OP_COND,shmod,1);
      break;
    case 466 ... 473:
      ret=Arm64SetValue(opc,ret,ARM64_OP_REG,argv[0],2);
      ret=Arm64SetValue(opc,ret,ARM64_OP_REG,argv[1],1);
      break;
    case 475 ... 557:
      ret=Arm64SetValue(opc,ret,ARM64_OP_REG,argv[0],2);
      ret=Arm64SetValue(opc,ret,ARM64_OP_REG,argv[1],1);
      break;
    case 559 ... 566:
      ret=Arm64SetValue(opc,ret,ARM64_OP_REG,argv[0],4);
      ret=Arm64SetValue(opc,ret,ARM64_OP_REG,argv[1],3);
      ret=Arm64SetValue(opc,ret,ARM64_OP_REG,argv[2],1);
      ret=Arm64SetValue(opc,ret,ARM64_OP_REG,argv[3],2);
      break;
    case 568 ... 603:
      ret=Arm64SetValue(opc,ret,ARM64_OP_REG,argv[0],3);
      ret=Arm64SetValue(opc,ret,ARM64_OP_REG,argv[1],2);
      ret=Arm64SetValue(opc,ret,ARM64_OP_REG,argv[2],1);
      break;
    case 604 ... 714:
      ret=Arm64SetValue(opc,ret,ARM64_OP_REG,argv[0],2);
      ret=Arm64SetValue(opc,ret,ARM64_OP_REG,argv[1],1);
      break;
  }
  *ptr=ret;
  return ptr+1;
}
Bool PrsAsmImm(CCmpCtrl *cc,CARMAddrMode *arg,U8 reg_type='X')
{
  I64 old_flags=cc->flags;
  arg->local_asm_undef_hash=NULL;
  arg->glbl_asm_undef_hash=NULL;
  cc->asm_undef_hash=NULL;
  cc->abs_cnts=0;
  cc->flags&=~(CCF_UNRESOLVED+CCF_LOCAL);
  cc->flags|=CCF_ASM_EXPRESSIONS;
  if(cc->token=='[')
      LexExcept(cc,"Expected an expression at ");
//Ignore register expressions
  if(cc->token==TK_IDENT) {
    if(cc->cur_str[0]==reg_type&&0<=Str2I64(cc->cur_str+1)<=31)
      LexExcept(cc,"Expected an expression at ");
  }
  if (!IsLexExpression2Bin(cc,&arg->machine_code)) {
    LexSkipEol(cc);
  } else {
    if (cc->abs_cnts.externs)
      LexExcept(cc,"Extern Not Allowed at ");
    if (cc->flags & CCF_UNRESOLVED) {
      if (cc->flags & CCF_LOCAL) {
	arg->local_asm_undef_hash=cc->asm_undef_hash;
	cc->asm_undef_hash=NULL;
      } else {
	arg->glbl_asm_undef_hash=cc->asm_undef_hash;
	cc->asm_undef_hash=NULL;
      }
    } else {
      arg->imm=(*arg->machine_code)();
      arg->glbl_asm_undef_hash=cc->asm_undef_hash;
      cc->asm_undef_hash=NULL;
      #ifndef TARGET_WASM
        Free(arg->machine_code); /* wasm machine_code is a table index */
#endif
      arg->machine_code=NULL;
    }
  }
  cc->flags=old_flags;
  return arg->imm;
}
I64 PrsAsmShift(CCmpCtrl *cc) {
  U8 *str=cc->cur_str;
  if(cc->token!=TK_IDENT)
    LexExcept(cc,"Expected Shmod at ");

  if(!StrCmp(str,"LSL")) {
    Lex(cc);
    return 0b00;
  }
  if(!StrCmp(str,"LSR")) {
    Lex(cc);
    return 0b01;
  }
  if(!StrCmp(str,"ASR")) {
    Lex(cc);
    return 0b10;
  }
  if(!StrCmp(str,"ROR")) {
    Lex(cc);
    return 0b11;
  }
  LexExcept(cc,"Expected Shmod at ");
}
I64 PrsAsmOption(CCmpCtrl *cc) {
  U8 *str=cc->cur_str;
  I64 ret=-1;
  if(cc->token!=TK_IDENT)
    LexExcept(cc,"Expected Shmod at ");
  
  if(!StrCmp(str,"UXTB")) {
    ret=0;
  pass:
    Lex(cc);
    return ret;
  }
  if(!StrCmp(str,"UXTH")) {
    ret=1;
    goto pass;
  }
  if(!StrCmp(str,"LSL")) {
    ret=0b10;
    goto pass;
  }
  if(!StrCmp(str,"UXTX")) {
    ret=0b11;
    goto pass;
  }

  if(!StrCmp(str,"SXTB")) {
    ret=0b100;
    goto  pass;
  }
  if(!StrCmp(str,"SXTH")) {
    ret=0b101;
    goto pass;
  }
  if(!StrCmp(str,"SXTW")) {
    ret=0b110;
    goto pass;
  }
  if(!StrCmp(str,"SXTX")) {
    ret=0b111;
    goto pass;
  }
  LexExcept(cc,"Expected a valid option at ");
  return 0;
}

I64 PrsAsmCond(CCmpCtrl *cc) {
  I64 tmp;
  if(cc->token==TK_IDENT) {
    if(!StrCmp("EQ",cc->cur_str))
      tmp=0;
    else if(!StrCmp("NE",cc->cur_str))
      tmp=1;
    else if(!StrCmp("CS",cc->cur_str))
      tmp=2;
    else if(!StrCmp("CC",cc->cur_str))
      tmp=3;
    else if(!StrCmp("MI",cc->cur_str))
      tmp=4;
    else if(!StrCmp("PL",cc->cur_str))
      tmp=5;
    else if(!StrCmp("VS",cc->cur_str))
      tmp=6;
    else if(!StrCmp("VC",cc->cur_str))
      tmp=7;
    else if(!StrCmp("HI",cc->cur_str))
      tmp=8;
    else if(!StrCmp("LS",cc->cur_str))
      tmp=9;
    else if(!StrCmp("GE",cc->cur_str))
      tmp=0xa;
    else if(!StrCmp("LT",cc->cur_str))
      tmp=0xb;
    else if(!StrCmp("GT",cc->cur_str))
      tmp=0xc;
    else if(!StrCmp("LE",cc->cur_str))
      tmp=0xd;
    else if(!StrCmp("AL",cc->cur_str))
      tmp=0xe;
    else if(!StrCmp("NV",cc->cur_str))
      tmp=0xf;
    else 
      goto fail;
    Lex(cc);
  } else {
    goto fail;
  }
  return tmp;
fail:;
  LexExcept(cc,"Expected valid condition at ");
}
I64 PrsAsmReg(CCmpCtrl *cc,I64 type='X') {
  I64 ret=-1;
  if(cc->token==TK_IDENT) {
    if(cc->cur_str[0]==type) {
      ret=Str2I64(cc->cur_str+1);
      if(ret>=32||ret<0)
        goto fail;
    } else
      goto fail;
  } else {
    goto fail;
  }
  Lex(cc);
  return ret;
fail:;
  LexExcept(cc,"Expected a register at");
}
U0 LexExpect(CCmpCtrl *cc,U64 t) {
  if(cc->token!=t)
    LexExcept(cc,"Unexpected token at ");
  Lex(cc);
}
I64 PrsARMInst(CCmpCtrl *cc,CAiwniosAOTBlob *blob) {
  I64 old_flags=cc->flags;
  Bool old_silent=Silent(TRUE);
  CArm64Opc *opc;
  CARMAddrMode imodes[16];
  CAsmPatch *patch;
  MemSet(imodes,0,sizeof(CARMAddrMode)*16);
  I64 argc=0,argv[16],mod=0,type,tmp;
  MemSet(argv,0,sizeof(I64)*16);
  I64 ret_opc=-1;
  I64 attempt=1;
  I64 passed=0;
  if(cc->token==TK_IDENT) {
    if(opc=HashFind(cc->cur_str,Fs->hash_table,HTT_OPCODE)) {
again:;
      argc=0;
      LexPush(cc);
      Lex(cc);
      while(opc=HashFind(opc->str,Fs->hash_table,HTT_OPCODE,attempt++)) {
        U64 specific=opc->specific;
        if(!specific)
	  specific='X';
        try {
	  passed=1;
	  switch(opc->num) {
	    case 6 ... 9:
	      argv[0]=PrsAsmReg(cc,specific);
	      LexExpect(cc,',');
	      argv[1]=PrsAsmImm(cc,&imodes[1],specific);
	      break;
	    case 11 ... 12:
	      argv[0]=PrsAsmReg(cc,specific);
	      LexExpect(cc,',');
	      argv[1]=PrsAsmImm(cc,&imodes[1],specific);
	      LexExpect(cc,',');
	      argv[2]=PrsAsmImm(cc,&imodes[2],specific);
	      break;
	    case 14:
	      LexExpect(cc,'.');
	      argv[0]=PrsAsmCond(cc);
	      argv[1]=PrsAsmImm(cc,&imodes[1],specific);
	      break;
	    case  16 ... 23:
	      LexExpect(cc,',');
	      argv[0]=PrsAsmImm(cc,&imodes[0],specific);
	      break;
	    case 26:
	      argv[0]=PrsAsmImm(cc,&imodes[0],specific);
	      break;
	    case 36 ... 40:
	      argv[0]=PrsAsmReg(cc,specific);
	      break;
	    case 41 ... 43:
	      argv[0]=PrsAsmImm(cc,&imodes[0],specific)>>2;
	      break;
	    case 46 ... 77:
	      argv[0]=PrsAsmReg(cc,specific);
	      LexExpect(cc,',');
	      argv[1]=PrsAsmReg(cc,specific);
	      LexExpect(cc,',');
	      argv[2]=PrsAsmReg(cc,specific);
	      LexExpect(cc,','); //,
	      LexExpect(cc,'['); //[
	      argv[3]=PrsAsmReg(cc,specific);
	      LexExpect(cc,']'); //]
	      break;
	    case 79 ... 85:
	      argv[0]=PrsAsmReg(cc,specific);
	      LexExpect(cc,',');
	      argv[1]=PrsAsmImm(cc,&imodes[1],specific);
	      break;
	    case 87 ... 88:
	    case 89 ... 90:
	    case 91 ... 94:
	    case 95 ... 96:
	      argv[0]=PrsAsmReg(cc,specific);
	      LexExpect(cc,',');
	      argv[1]=PrsAsmReg(cc,specific);
	      LexExpect(cc,',');
	      LexExpect(cc,'['); //[
	      argv[2]=PrsAsmReg(cc,'X');
	      LexExpect(cc,'+');// :
	      argv[3]=PrsAsmImm(cc,&imodes[3],'X');
	      LexExpect(cc,']'); //]
	      break;
	    case 110 ... 114:
	    case 115 ... 118:
	    case 119 ... 120:
	      argv[0]=PrsAsmReg(cc,specific);
	      LexExpect(cc,',');
	      argv[1]=PrsAsmReg(cc,specific);
	      LexExpect(cc,','); //,
	      LexExpect(cc,'['); //[
	      argv[2]=PrsAsmReg(cc,'X');
	      LexExpect(cc,'+');// +=
	      argv[3]=PrsAsmImm(cc,&imodes[3],'X');
	      LexExpect(cc,']'); //]
	      break;
	    case 122 ... 132:
	      argv[0]=PrsAsmReg(cc,specific);
	      LexExpect(cc,',');
	      argv[1]=PrsAsmReg(cc,specific);
	      LexExpect(cc,',');
	      LexExpect(cc,'['); //[
	      argv[2]=PrsAsmReg(cc,'X');
	      LexExpect(cc,TK_ADD_EQU);// +=
	      argv[3]=PrsAsmImm(cc,&imodes[3],'X');
	      LexExpect(cc,']'); //]
	      break;
	    case 98 ... 108:
	      argv[0]=PrsAsmReg(cc,specific);
	      LexExpect(cc,',');
	      argv[1]=PrsAsmReg(cc,specific);
	      LexExpect(cc,',');
	      LexExpect(cc,'['); //[
	      argv[2]=PrsAsmReg(cc,'X');
	      LexExpect(cc,','); //,
	      LexExpect(cc,TK_ADD_EQU);// +=
	      argv[3]=PrsAsmImm(cc,&imodes[3],'X');
	      LexExpect(cc,']'); //]
	      break;
	    case 134 ... 157:
	      argv[0]=PrsAsmReg(cc,specific);
	      LexExpect(cc,',');
	      LexExpect(cc,'['); //[
	      argv[1]=PrsAsmReg(cc,'X');
	      LexExpect(cc,'+');
	      argv[2]=PrsAsmImm(cc,&imodes[2],'X');
	      LexExpect(cc,']'); //]
	      break;
	    case 183 ... 196:
	      argv[0]=PrsAsmReg(cc,specific);
	      LexExpect(cc,',');
	      LexExpect(cc,'['); //[
	      argv[1]=PrsAsmReg(cc,'X');
	      LexExpect(cc,'+');
	      argv[2]=PrsAsmImm(cc,&imodes[2],'X');
	      LexExpect(cc,']'); //]
	      break;
	    case 158 ... 181:
	      argv[0]=PrsAsmReg(cc,specific);
	      LexExpect(cc,',');
	      LexExpect(cc,'['); //[
	      argv[1]=PrsAsmReg(cc,'X');
	      LexExpect(cc,',');
	      LexExpect(cc,TK_ADD_EQU);
	      argv[2]=PrsAsmImm(cc,&imodes[2],'X');
	      LexExpect(cc,']'); //]
	      break;
	    case 197 ... 219:
	      argv[0]=PrsAsmReg(cc,specific);
	      LexExpect(cc,',');
	      LexExpect(cc,'['); //[
	      argv[1]=PrsAsmReg(cc,'X');
	      LexExpect(cc,TK_ADD_EQU);
	      argv[2]=PrsAsmImm(cc,&imodes[2],'X');
	      LexExpect(cc,']'); //]
	      break;
	    case 220 ... 245:
	      argv[0]=PrsAsmReg(cc,specific);
	      LexExpect(cc,',');
	      LexExpect(cc,'['); //[
	      argv[1]=PrsAsmReg(cc,'X');
	      LexExpect(cc,'+');
	      argv[2]=PrsAsmReg(cc,'X');
	      if(cc->token==',') {
		Lex(cc);
		argv[3]=PrsAsmOption(cc);
		if(cc->token==',') {
		  Lex(cc);
		  argv[4]=PrsAsmImm(cc,&imodes[3],'X');
		} else
		  argv[4]=0;
	      } else {
		argv[3]=0b111;
		argv[4]=0;
	      }
	      LexExpect(cc,']'); //]
	      break;
	    case 246 ... 270:
	      argv[0]=PrsAsmReg(cc,specific);
	      LexExpect(cc,',');
	      LexExpect(cc,'['); //[
	      argv[1]=PrsAsmReg(cc,'X');
	      LexExpect(cc,'+');
	      argv[2]=PrsAsmImm(cc,&imodes[2],'X');
	      LexExpect(cc,']'); //]
	      break;
	    case 272:
	    case 273:
	      argv[0]=PrsAsmReg(cc,specific);
	      LexExpect(cc,',');
	      argv[1]=PrsAsmImm(cc,&imodes[1],specific);
	      break;
	    case 275 ... 282:
	    case 284 ... 287:
	    case 288 ... 291:
	    case 300 ... 302:
	    case 303 ... 305:
	      argv[0]=PrsAsmReg(cc,specific);
	      LexExpect(cc,',');
	      argv[1]=PrsAsmReg(cc,specific);
	      LexExpect(cc,',');
	      argv[2]=PrsAsmImm(cc,&imodes[2],specific);
	      break;
	    case 293 ... 298:
	      argv[0]=PrsAsmReg(cc,specific);
	      LexExpect(cc,',');
	      argv[1]=PrsAsmImm(cc,&imodes[1],specific);
	      LexExpect(cc,',');
	      if(cc->token!=TK_I64)
		LexExcept(cc,"Expected a shift amount at ");
	      argv[2]=cc->cur_i64;
	      Lex(cc);
	      break;
	    case 307 ... 308:
	      argv[0]=PrsAsmReg(cc,specific);
	      LexExpect(cc,',');
	      argv[1]=PrsAsmReg(cc,specific);
	      LexExpect(cc,',');
	      argv[2]=PrsAsmReg(cc,specific);
	      break;
	    case 310 ... 318:
	    case 319 ... 326:
	    case 328 ... 331:
	    case 332 ... 335:
	      argv[0]=PrsAsmReg(cc,specific);
	      LexExpect(cc,',');
	      argv[1]=PrsAsmReg(cc,specific);
	      LexExpect(cc,',');
	      argv[2]=PrsAsmReg(cc,specific);
	      if(cc->token==',') {
	        LexExpect(cc,',');
	        argv[3]=PrsAsmShift(cc);
	        LexExpect(cc,',');
	        argv[4]=PrsAsmImm(cc,&imodes[4],specific);
	      } else {
	        argv[3]=0;
	        argv[4]=0;
	      }
	      break;
	    case 337 ... 344:
	      argv[0]=PrsAsmReg(cc,specific);
	      LexExpect(cc,',');
	      argv[1]=PrsAsmReg(cc,specific);
	      LexExpect(cc,',');
	      argv[2]=PrsAsmReg(cc,specific);
	      LexExpect(cc,',');
	      argv[3]=PrsAsmOption(cc);
	      // A modifier followed by a count is not this legacy extended
	      // form. Let the original row search try the shifted form.
	      if(cc->token==',')
	        LexExcept(cc,"Unexpected trailing extended-register operand at ");
	      break;
	    case 346 ... 353:
	      argv[0]=PrsAsmReg(cc,specific);
	      LexExpect(cc,',');
	      argv[1]=PrsAsmReg(cc,specific);
	      LexExpect(cc,',');
	      argv[2]=PrsAsmReg(cc,specific);
	      break;
	    case 364 ... 372:
	      LexExpect(cc,'.');
	      argv[0]=PrsAsmCond(cc);
	      argv[1]=PrsAsmReg(cc,specific);
	      LexExpect(cc,',');
	      argv[2]=PrsAsmReg(cc,specific);
	      LexExpect(cc,',');
	      argv[3]=PrsAsmReg(cc,specific);
	      break;
	    case 374 ... 383:
	      argv[0]=PrsAsmReg(cc,specific);
	      LexExpect(cc,',');
	      argv[1]=PrsAsmReg(cc,specific);
	      LexExpect(cc,',');
	      argv[2]=PrsAsmReg(cc,specific);
	      LexExpect(cc,',');
	      argv[3]=PrsAsmReg(cc,specific);
	      break;
	    case 385 ... 404:
	      argv[0]=PrsAsmReg(cc,specific);
	      LexExpect(cc,',');
	      argv[1]=PrsAsmReg(cc,specific);
	      LexExpect(cc,',');
	      argv[2]=PrsAsmReg(cc,specific);
	      LexExpect(cc,',');
	      break;
	    case 406 ... 434:
	      argv[0]=PrsAsmReg(cc,specific);
	      LexExpect(cc,',');
	      argv[1]=PrsAsmReg(cc,specific);
	      break;
	    case 441 ... 458:
	      argv[0]=PrsAsmReg(cc,specific);
	      LexExpect(cc,',');
	      argv[1]=PrsAsmReg(cc,specific);
	      LexExpect(cc,',');
	      argv[2]=PrsAsmReg(cc,specific);
	      break;
	    case 460 ... 461:
	      LexExpect(cc,'.');
	      argv[0]=PrsAsmCond(cc);
	      argv[1]=PrsAsmReg(cc,specific);
	      LexExpect(cc,',');
	      argv[2]=PrsAsmReg(cc,specific);
	      LexExpect(cc,',');
	      argv[3]=PrsAsmReg(cc,specific);
	      break;
	    case 466 ... 473:
	    case 475 ... 557:
	      argv[0]=PrsAsmReg(cc,specific);
	      LexExpect(cc,',');
	      argv[1]=PrsAsmReg(cc,specific);
	      break;
	    case 559 ... 566:
	      argv[0]=PrsAsmReg(cc,specific);
	      LexExpect(cc,',');
	      argv[1]=PrsAsmReg(cc,specific);
	      LexExpect(cc,',');
	      argv[2]=PrsAsmReg(cc,specific);
	      LexExpect(cc,',');
	      argv[3]=PrsAsmReg(cc,specific);
	      break;
	    case 568 ... 603:
	      argv[0]=PrsAsmReg(cc,specific);
	      LexExpect(cc,',');
	      argv[1]=PrsAsmReg(cc,specific);
	      LexExpect(cc,',');
	      argv[2]=PrsAsmReg(cc,specific);
	      break;
	    case 604 ... 714:
	      argv[0]=PrsAsmReg(cc,specific);
	      LexExpect(cc,',');
	      argv[1]=PrsAsmReg(cc,specific);
	      break;
	    case 1420:break;
	    default:
	      LexExcept(cc,"Un-implemented Opcode at ");
	  }
        } catch {
	  Fs->catch_except=TRUE;
	  passed=0;
        }
        if(passed) {
	  ret_opc=0; //Clear -1 bit
	  if(!AsmOpc(opc,&ret_opc,mod,argv)) {
	    ret_opc=-1;
	    goto fail;
	  }
	  LexPopNoRestore(cc);
	  break;
        } else {
fail:;
	  LexPopRestore(cc);
	  goto again;
        }
      }
    }
  }
  if(ret_opc>-1) {
    patch=CAlloc(sizeof CAsmPatch);
    patch->addr=blob->len;
    patch->sz=4;
    patch->opcode=opc;
    MemCpy(patch->args,argv,16*8);
    MemCpy(patch->imodes,imodes,16*sizeof(CARMAddrMode));
    AddBytesToBuf(&blob->data,&blob->len,4,&ret_opc);
    QueIns(patch,blob->asm_patches->last);
  }
  cc->flags=old_flags;
  Silent(old_silent);
  return ret_opc;
}


U0 AsmResolvePatches(CCmpCtrl *cc,CQue *patches,CQue *local_labels=NULL,
                   CAsmUndefHash **owned_local_refs=NULL) {
  CAsmPatch *patch;
  CToFill *target;
  I64 b,i,a;
  CAsmUndefHash *tab,*cur;
  CHashImport *h;
  CMemberLst *mlst;
  CHashExport *exp;
  CCodeMisc *cm;
  CArm64Opc *opc;
  CARMAddrMode *imode;
  Bool local;
  patch=patches->next;
  while(patch!=patches) {
    for(a=0;a!=16;++a) {
      imode=&patch->imodes[a];
      if(!imode->machine_code) goto nxt;
      if(tab=imode->local_asm_undef_hash) {
        local=TRUE;
      } else {
        tab=imode->glbl_asm_undef_hash;
        local=FALSE;
      }
      if(!tab) {
	goto nxt;
      }
      // Capture the label identity before destroying the unresolved chain.
      // Only a reference to one local symbol defined in this blob (plus
      // any expression addend) gets converted from byte to word units.
      if(local_labels && local && a==1 && patch->opcode && Arm64LocalCBLayout(patch->opcode)
          && !tab->next && (tab->hash->type&HTF_LOCAL)) {
        for(target=local_labels->next;target!=local_labels;target=target->next) {
          if(!StrCmp(tab->hash->str,target->h->str)) {
            imode->local_cb_fixup=TRUE;
            break;
          }
        }
      }
      cur=tab;
      while(cur) {
        if(cc->coc.coc_next_misc)
	  for(cm=cc->coc.coc_next_misc;cm!=&cc->coc.coc_next_misc;cm=cm->next) {
	    if(cm->addr2!=INVALID_PTR&&
		  cm->type==CMT_GOTO_LABEL&&cm->str&&
		  !StrCmp(cm->str,cur->hash->str)) {
	      exp=CAlloc(sizeof CHashExport);
	      exp->type=HTT_EXPORT_SYS_SYM|HTF_RESOLVE;
	      exp->str=StrNew(cm->str);
	      exp->val=cm->addr2;
	      HashAdd(exp,Fs->hash_table);
	      SysSymImportsResolve(cur->hash->str,0);
	      HashRemDel(exp,Fs->hash_table);
	      goto resolved;
	    }
	  }
//See AIWNIOS_PrsExp.HC
        if(cc->htc.fun) {
	  i=StrLen(cc->htc.fun->str);
	  if(!StrNCmp(cur->hash->str,cc->htc.fun->str,i)) {
	    if(cur->hash->str[i]=='.'&&
		  MemberFind(cur->hash->str+i+1,cc->htc.fun)) {
	      exp=CAlloc(sizeof CHashExport);
	      exp->type=HTT_EXPORT_SYS_SYM|HTF_RESOLVE;
	      exp->str=StrNew(cur->hash->str);
//Stack grows down,I should make the offsets be accordingly
	      exp->val=-MemberFind(cur->hash->str+i+1,cc->htc.fun)->offset;
	      HashAdd(exp,Fs->hash_table);
	      SysSymImportsResolve(cur->hash->str,0);
	      HashRemDel(exp,Fs->hash_table);
	      goto resolved;
	    }
	  }
        }
        SysSymImportsResolve(cur->hash->str,0);
resolved:
        cur=cur->next;
      }
do_it:
      imode->imm=(*imode->machine_code)();
      Free(imode->machine_code);
      imode->machine_code=NULL;
      if(owned_local_refs) {
        while(tab) {
          cur=tab->next;
          // These exact local placeholders were allocated by this blob's
          // expressions. They are distinct from the label declaration.
          if(tab->hash->type&HTF_LOCAL) {
            tab->next=*owned_local_refs;
            *owned_local_refs=tab;
          } else
            Free(tab);
          tab=cur;
        }
      } else if(tab)
        LinkedLstDel(tab);
      patch->args[a]=imode->imm;
nxt:;
    }
    patch=patch->next;
  }
}
U0 JITFixupAiwniosAOTBlob(CCmpCtrl *cc,CAiwniosAOTBlob *blob,U8 *buf) {
  CToFill *to_fill=blob->to_fill,*tmp_to_fill;
  CAsmPatch *patch,*next_patch,*tmpp;
  Bool rel;
  I64 tmp,sz;
  CArm64Opc *opc,a;
  CARMAddrMode *amode;
  CAsmUndefHash *owned_local_refs=NULL,*done_local_ref;
  U8 *local_cb_error=NULL;
  tmp_to_fill=to_fill->next;
  while(tmp_to_fill!=to_fill) {
    tmp_to_fill->h->type&=~HTF_UNRESOLVED;
    tmp_to_fill->h->type|=HTF_RESOLVE;
    tmp_to_fill->h->val+=buf;

    tmp_to_fill=tmp_to_fill->next;
  }
  if(cc->flags&CCF_AOT_COMPILE)
    AsmResolvePatches(cc,blob->asm_patches);
  else
    AsmResolvePatches(cc,blob->asm_patches,blob->to_fill,&owned_local_refs);
//If our relocations are not realtive,add the ptr to result
  patch=blob->asm_patches->next;
  if(cc->flags&CCF_AOT_COMPILE) {
    tmpp=patch;
    while(tmpp!=blob->asm_patches) {
      switch(tmpp->opcode->num) {//Synchronized with the switch below
      case 6 ... 9:
      case 11 ... 12:
      case 14:
      case 41 ... 43:
      case 79 ... 85:
        LexExcept(cc,"AOT assembler not implemented yet for relocs");
      }
      tmpp=tmpp->next;
    }
    return;
  }
  while(patch!=blob->asm_patches) {
    next_patch=patch->next;
    rel=FALSE;
    for(a=0;a!=16;++a) {
      amode=&patch->imodes[a];
      if(opc=patch->opcode) {
        switch(opc->num) {//Synchronized with the switch above
	  case 6 ... 9:
	    if(a==1) {
	      amode->imm-=ToI64(&buf[patch->addr]);
	      patch->args[a]=amode->imm;
	      if(amode->local_cb_fixup) {
	        I64 delta=amode->imm;
	        if(delta&3)
	          local_cb_error="AArch64 local compare-branch displacement is not 4-byte aligned at ";
	        else if(delta<-(1<<20) || delta>(1<<20)-4)
	          local_cb_error="AArch64 local compare-branch displacement is out of signed 21-bit range at ";
	        if(local_cb_error) goto release_transient_labels;
	        patch->args[a]=delta/4;
	      }
	    }
	    break;
	  case 14:
	  case 79 ... 85:
	    if(a==1) {
	      amode->imm-=ToI64(&buf[patch->addr]);
	      patch->args[a]=amode->imm;
	    }
	    break;
	  case 11 ... 12:
	    if(a==2) {
	      amode->imm-=ToI64(&buf[patch->addr]);
	      patch->args[a]=amode->imm;
	    }
	    break;
	  case 41 ... 43:
	    if(a==0) {
	      amode->imm-=ToI64(&buf[patch->addr]);
	      patch->args[a]=amode->imm>>2;
	    }
	    break;
        }
      }
    }
    if(patch->opcode)
      AsmOpc(patch->opcode,&buf[patch->addr],0,patch->args);
    else
      MemCpy(&buf[patch->addr],&patch->args[a],patch->sz);
    patch=next_patch;
  }
release_transient_labels:;
  // The pending JIT block inserted these exact nodes before resolution.
  // On rejection even its exports are provisional. Remove by identity in
  // the table that installed them, never by name (which can shadow an
  // earlier successful definition). Keep the established success path.
  tmp_to_fill=to_fill->next;
  while(tmp_to_fill!=to_fill) {
    if(local_cb_error)
      HashRemDel(tmp_to_fill->h,cc->htc.glbl_hash_table);
    else if(!(tmp_to_fill->h->type&HTF_EXPORT))
      HashRemDel(tmp_to_fill->h,Fs->hash_table);
    tmp_to_fill=tmp_to_fill->next;
  }
  while(owned_local_refs) {
    done_local_ref=owned_local_refs;
    owned_local_refs=done_local_ref->next;
    // Remove only this failed blob's local reference nodes, not symbols
    // with the same spelling owned by another blob or by a global export.
    if(local_cb_error)
      HashRemDel(done_local_ref->hash,cc->htc.glbl_hash_table);
    Free(done_local_ref);
  }
  if(local_cb_error)
    LexExcept(cc,local_cb_error);
}



U0 AiwniosAOTBlobDel(CAiwniosAOTBlob *b) {
  QueDel(b->asm_patches);
  QueDel(b->to_fill);
  Free(b->asm_patches);
  Free(b->to_fill);
  Free(b->data);
  Free(b);
}


CAiwniosAOTBlob *PrsAsmBlk(CCmpCtrl *cc,I64 flags=0) {
  Bool one_ins=FALSE;
  if(flags&CMPF_ONE_ASM_INS) {
    one_ins=TRUE;
    goto enter0;
  }
  if(cc->token==TK_IDENT&&cc->hash_entry&&!StrCmp(cc->hash_entry->str,"asm")) {
    if(Lex(cc)!='{')
      LexExcept(cc,"Expected a '{' at");
    Lex(cc);
    goto enter0;
  } else if(cc->token==TK_IDENT) {
    one_ins=TRUE;
    if(cc->hash_entry&&cc->hash_entry->type&HTT_OPCODE)
      goto enter0;
  }
  return NULL;
enter0:
  CAiwniosAOTBlob *ret_blob;
  I64 scope=0;
  CQue *asm_patches=MAlloc(sizeof CQue),*to_fill=MAlloc(sizeof CQue);
  I64 arg_cnt,best_sz,sz,tmp,idx;
  U8 *buf=MAlloc(64),dummy[STR_LEN],*fbuf;

  CCodeMisc *cm;
  CHashExport *exp;
  CHashImport *imp;
  CToFill *tmp_to_fill;
  CARMAddrMode *tmp_mode;
  CAsmPatch *patch,*next_patch;
  QueInit(asm_patches);
  QueInit(to_fill);
  ret_blob=CAlloc(sizeof CAiwniosAOTBlob);
  ret_blob->to_fill=to_fill;
  ret_blob->asm_patches=asm_patches;
  ret_blob->len=0;  
  ret_blob->data=buf;
enter:
  if(PrsARMInst(cc,ret_blob)>=0) {
  } else if(cc->token==TK_IDENT&&cc->hash_entry&&cc->hash_entry->type&(HTT_ASM_KEYWORD|HTT_KEYWORD)) {
    if(!StrCmp(cc->hash_entry->str,"IMPORT")) {
//TODO
    } else if(!StrCmp(cc->hash_entry->str,"BINFILE")) {
      if(Lex(cc)!=TK_STR)
        LexExcept(cc,"Expected a filename.");
      if(!FileFind(cc->cur_str))
        LexExcept(cc,"File not found");
      fbuf=FileRead(cc->cur_str,&sz);
      AddBytesToBuf(&ret_blob->data,&ret_blob->len,sz,fbuf);
      Free(fbuf);
      goto enter;
    } else if(!StrCmp(cc->hash_entry->str,"DU8")) {
      sz=1;
duxx:
      Lex(cc);
//Perhaps is an unlinked label
      while(TRUE) {
        if(cc->token==TK_STR) {
	  idx=0;
	  while(tmp=cc->cur_str[idx++])
	    AddBytesToBuf(&ret_blob->data,&ret_blob->len,sz,&tmp);
	  Lex(cc);
        } else {
	  tmp_mode=CAlloc(sizeof CARMAddrMode);
	  patch=CAlloc(sizeof CAsmPatch);
	  tmp=PrsAsmImm(cc,&patch->imodes[0]);
	  patch->addr=ret_blob->len;
	  patch->sz=sz;
	  QueIns(patch,asm_patches);
	  AddBytesToBuf(&ret_blob->data,&ret_blob->len,sz,&tmp);
        }
        if(cc->token==',') {
	  Lex(cc);
        } else if(cc->token==';') {
	  Lex(cc);
	  break;
        } else {
	  LexExcept(cc,"Expected a ',' or ';'.");
        }
      }
      goto enter;
    } else if(!StrCmp(cc->hash_entry->str,"DU16")) {
      sz=2;
      goto duxx;
    } else if(!StrCmp(cc->hash_entry->str,"DU32")) {
      sz=4;
      goto duxx;
    } else if(!StrCmp(cc->hash_entry->str,"DU64")) {
      sz=8;
      goto duxx;
    }
  } else if(cc->token==TK_IDENT) {
    StrCpy(dummy,cc->cur_str);
    switch(Lex(cc)) {
      start:
        exp=CAlloc(sizeof(CHashExport));
        HashSrcFileSet(cc,exp);
        exp->type=HTT_EXPORT_SYS_SYM;
        exp->val=ret_blob->len;
        exp->str=StrNew(dummy);
        tmp_to_fill=CAlloc(sizeof CToFill);
        tmp_to_fill->h=exp;
        QueIns(tmp_to_fill,to_fill);
        case ':':
	  break;
        case TK_DBL_COLON:
	  exp->type|=HTF_EXPORT;
	  break;
        default:
	  LexExcept(cc,"Expected a ':'");
      end:;
        Lex(cc);
        if(StrNCmp("@@",dummy,2)) {
	  cc->asm_local_scope++;
        } else {
	  tmp=exp->str;
	  exp->str=MStrPrint("%d.%s",cc->asm_local_scope,tmp);
	  Free(tmp);
        }
        HashAdd(exp,cc->htc.glbl_hash_table);
    }
    goto enter;
  } else if(cc->token==';') {
    Lex(cc);
    goto enter;
  } else if(cc->token!='}') {
    QueDel(to_fill);
    Free(buf);
    LexExcept(cc,"Expected a '}' at ");
  }
  if(!one_ins) {
    if(cc->token!='}')
      goto enter;
    if(Lex(cc)!=';') {
      Lex(cc);
      QueDel(to_fill);
      Free(buf);
      LexExcept(cc,"Expected a ';'.");
    }
  }
fin:
  return ret_blob;
}
