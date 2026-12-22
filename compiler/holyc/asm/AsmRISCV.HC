// opcode-type tags.  Stock used multi-character HolyC constants such
// as 'SC' and 'LR', whose numeric values are ~20K-60K; the HolyC compiler then
// expands switch(op_type) into a 59K-way linear chain (~90K locals), which
// makes MIR's SSA construction pathological under qemu-user.  Small dense tags
// keep the switch compact without changing assembler semantics.
#define OT_SC  1
#define OT_R   2
#define OT_LR  3
#define OT_RS  4
#define OT_R2  5
#define OT_Il  6
#define OT_I   7
#define OT_S   8
#define OT_Ss  9
#define OT_Rs 10
#define OT_B  11
#define OT_U  12
#define OT_J  13
#define OT_PS 14
#define OT_FE 15
// Normalized C bridge result: [word, byte size, typed local fixup].
#define RV_CTRL_BRANCH13 1
#define RV_CTRL_JAL21 2
#define RV_CTRL_MISALIGNED 2
#define RV_CTRL_RANGE 3
// GPR base displacements are numeric addresses/offsets, never PC-relative.
#define RV_MEM_I12 1
#define RV_MEM_S12 2
#define RV_MEM_RANGE 2
class CAiwniosAOTBlob {
  CQue *asm_patches;
  CQue *to_fill;
  I64 len;
  U8 *data;
  //private,used when placing ->data into it's final location
  U8 **final_start_addr;
};
class CRiscVOpcode:CHashOpcode  {
  U32 opc,f3,f7,extra;
  U64 args[4];
  U64 op_type;
  Bool is_flt_style;
};
class CAddrMode {
  U64 type;
  U64 value;
  U64 reg;
  CCodeMisc *label;
  CAsmUndefHash *local_asm_undef_hash;
  CAsmUndefHash *glbl_asm_undef_hash;
  I64 (*machine_code)();
  Bool resolved;
};
class CAsmPatch:CQue  {
  CAddrMode *args [4];
  CAddrMode *imm;
  CRiscVOpcode *opcode;
  I64 addr,sz,control_fixup,mem_fixup;
};

class CToFill:CQue {
  CHashExport *h;
};
extern I64 AsmOpcode0(CAiwniosAOTBlob *blob,CRiscVOpcode *o,Bool add=FALSE);

U0 AsmResolvePatches(CCmpCtrl *cc,CQue *patches) {
  CAsmPatch *patch;
  I64 b,i;
  CAsmUndefHash *tab,*cur;
  CHashImport *h;
  CMemberLst *mlst;
  CHashExport *exp;
  CCodeMisc *cm;
  CRiscVOpcode *opc;
  Bool local;
  patch=patches->next;
  while(patch!=patches) {
    if(!patch->imm) goto nxt;
    if(!patch->imm->machine_code) goto nxt;
    if(tab=patch->imm->local_asm_undef_hash) {
      local=TRUE;
    } else {
      tab=patch->imm->glbl_asm_undef_hash;
      local=FALSE;
    }
    if(!tab) goto nxt;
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
    patch->imm->value=(*patch->imm->machine_code)();
    Free(patch->imm->machine_code);
    patch->imm->machine_code=NULL;
    LinkedLstDel(tab);
nxt:
    patch=patch->next;
  }
}
U0 AsmRvControlExcept(CCmpCtrl *cc,I64 status) {
  if(status==RV_CTRL_MISALIGNED)
    LexExcept(cc,"RV64 branch/jump offset must be 2-byte aligned.");
  else if(status==RV_CTRL_RANGE)
    LexExcept(cc,"RV64 branch/jump offset out of signed range.");
  else
    LexExcept(cc,"Invalid RV64 branch/jump encoding.");
}
U0 AsmRvCheckShiftCount(CCmpCtrl *cc,CRiscVOpcode *opc,U64 count) {
  // OP-IMM-32 uses a five-bit count; OP-IMM uses six. Because count is
  // unsigned, a negative expression also exceeds the applicable limit.
  if(opc->opc==0x1b) {
    if(count>31)
      LexExcept(cc,"RV64 word shift immediate must be in [0,31].");
  } else if(count>63)
    LexExcept(cc,"RV64 shift immediate must be in [0,63].");
}
U0 JITFixupAiwniosAOTBlob(CCmpCtrl *cc,CAiwniosAOTBlob *blob,U8 *buf) {
  CToFill *to_fill=blob->to_fill,*tmp_to_fill;
  CAsmPatch *patch,*next_patch;
  Bool rel;
  I64 tmp,sz,status;
  CRiscVOpcode *opc;
  tmp_to_fill=to_fill->next;
  while(tmp_to_fill!=to_fill) {
    tmp_to_fill->h->type&=~HTF_UNRESOLVED;
    tmp_to_fill->h->type|=HTF_RESOLVE;
    tmp_to_fill->h->val+=buf;

    tmp_to_fill=tmp_to_fill->next;
  }
  AsmResolvePatches(cc,blob->asm_patches);
//If our relocations are not realtive,add the ptr to result
  patch=blob->asm_patches->next;
  if(cc->flags&CCF_AOT_COMPILE) {
    if(patch!=blob->asm_patches)
      LexExcept(cc,"AOT assembler not implemented yet for relocs");
    return;
  }
  while(patch!=blob->asm_patches) {
    next_patch=patch->next;
    rel=FALSE;
    if(!patch->control_fixup && !patch->mem_fixup && (opc=patch->opcode)) {
      if(!StrCmp(opc->str,"JAL"))
        rel=TRUE;
      else if(!StrCmp(opc->str,"AUIPC"))
        rel=TRUE;
      if(opc->op_type==OT_B)
        rel=TRUE;
    }
    if(patch->imm) {
      if(patch->opcode && patch->opcode->op_type==OT_Rs)
        AsmRvCheckShiftCount(cc,patch->opcode,patch->imm->value);
      patch->imm->resolved=TRUE;
      if(patch->control_fixup) {
        status=__HC_AsmRvControlFixup(&buf[patch->addr],patch->sz,
                                     patch->control_fixup,patch->imm->value);
        if(status)
          AsmRvControlExcept(cc,status);
      } else if(patch->mem_fixup) {
        status=__HC_AsmRvMemFixup(&buf[patch->addr],patch->sz,
                                 patch->mem_fixup,patch->imm->value);
        // Keep the historical low-12-bit field behavior for a raw expression
        // outside the normalized signed-displacement contract.
        if(status==RV_MEM_RANGE)
          buf[patch->addr](U32)=AsmOpcode0(blob,patch->opcode,patch->args);
        else if(status)
          LexExcept(cc,"Invalid RV64 load/store fixup.");
      } else {
        if(rel)
          patch->imm->value-=ToI64(&buf[patch->addr]);
        if(patch->opcode)
          buf[patch->addr](U32)=AsmOpcode0(blob,patch->opcode,patch->args);
        else
          MemCpy(&buf[patch->addr],&patch->imm->value,patch->sz);
      }
      Free(patch->imm);
      patch->imm=NULL;
    }
    patch=next_patch;
  }
  tmp_to_fill=to_fill->next;
  while(tmp_to_fill!=to_fill) {
    if(!(tmp_to_fill->h->type&HTF_EXPORT))
      HashRemDel(tmp_to_fill->h,Fs->hash_table);
    tmp_to_fill=tmp_to_fill->next;
  }
}



U0 AiwniosAOTBlobDel(CAiwniosAOTBlob *b) {
  QueDel(b->asm_patches);
  QueDel(b->to_fill);
  Free(b->asm_patches);
  Free(b->to_fill);
  Free(b->data);
  Free(b);
}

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


// R/I/S/B/U/J share AIR/Assemblair bit packing. FENCE keeps its own layout.
I64 MaskN(U64 data,I64 shift,I64 width) {
  return (data&(1<<width-1))<<shift;
}
I64 RISCV_R(I64 f7, I64 s2, I64 s1, I64 f3, I64 d,
                I64 opc) {
  return __HC_AsmRvR(f7,s2,s1,f3,d,opc);
}
I64 RISCV_I(I64 imm, I64 s1, I64 f3, I64 d, I64 opc) {
  return __HC_AsmRvI(imm,s1,f3,d,opc);
}
I64 RISCV_S(I64 imm115, I64 s1, I64 f3,I64 d,
                I64 opc) {
  return __HC_AsmRvS(imm115,s1,f3,d,opc);
}
I64 RISCV_B(I64 imm, I64 s1, I64 s2, I64 f3, I64 opc) {
  return __HC_AsmRvB(imm,s1,s2,f3,opc);
}
I64 RISCV_U(I64 imm3112, I64 d, I64 opc) {
  return __HC_AsmRvU(imm3112,d,opc);
}
I64 RISCV_J(I64 imm_wtf, I64 d, I64 opc) {
  return __HC_AsmRvJ(imm_wtf,d,opc);
}
I64 RISCV_FENCE(I64 fm,I64 pred,I64 succ,I64 s1,I64 f3,I64 d,I64 opc) {
  return MaskN(fm, 28, 4) | MaskN(pred, 24, 4) | MaskN(succ, 20, 4) |
         MaskN(s1, 15, 5) | MaskN(f3, 12, 3) | MaskN(d, 7, 5) | MaskN(opc, 0, 7);
}

U0 AddrModeDel(CAddrMode *md) {
  if(md->local_asm_undef_hash)
    LinkedLstDel(md->local_asm_undef_hash);
  if(md->glbl_asm_undef_hash)
    LinkedLstDel(md->glbl_asm_undef_hash);
  Free(md->machine_code);
  Free(md);
}



Bool PrsAsmImm(CCmpCtrl *cc,CAddrMode *arg)
{
  I64 old_flags=cc->flags;
  arg->local_asm_undef_hash=NULL;
  arg->glbl_asm_undef_hash=NULL;
  cc->asm_undef_hash=NULL;
  cc->abs_cnts=0;
  cc->flags&=~(CCF_UNRESOLVED+CCF_LOCAL);
  cc->flags|=CCF_ASM_EXPRESSIONS;
  if (!IsLexExpression2Bin(cc,&arg->machine_code)) {
    return FALSE;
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
      arg->resolved=TRUE;
      arg->value=(*arg->machine_code)();
      arg->glbl_asm_undef_hash=cc->asm_undef_hash;
      cc->asm_undef_hash=NULL;
      #ifndef TARGET_WASM
        Free(arg->machine_code); /* wasm machine_code is a table index */
#endif
      arg->machine_code=NULL;
    }
  }
  cc->flags=old_flags;
 return TRUE;
}
I64 Name2Reg(U8 *name) {
  if(!StrCmp(name,"zero"))
    return 0;
  if(!StrCmp(name,"ra"))
    return 1;
  if(!StrCmp(name,"sp"))
    return 2;
  if(!StrCmp(name,"gp"))
    return 3;
  if(!StrCmp(name,"tp"))
    return 4;
  if(!StrCmp(name,"t0"))
    return 5;
  if(!StrCmp(name,"t1"))
    return 6;
  if(!StrCmp(name,"t2"))
    return 7;
  if(!StrCmp(name,"fp"))
    return 8;
  if(!StrCmp(name,"s0"))
    return 8;
  if(!StrCmp(name,"s1"))
    return 9;
  if(!StrCmp(name,"a0"))
    return 10;
  if(!StrCmp(name,"a1"))
    return 11;
  if(!StrCmp(name,"a2"))
    return 12;
  if(!StrCmp(name,"a3"))
    return 13;
  if(!StrCmp(name,"a4"))
    return 14;
  if(!StrCmp(name,"a5"))
    return 15;
  if(!StrCmp(name,"a6"))
    return 16;
  if(!StrCmp(name,"a7"))
    return 17;

  if(!StrCmp(name,"s2"))
    return 18;
  if(!StrCmp(name,"s3"))
    return 19;
  if(!StrCmp(name,"s4"))
    return 20;
  if(!StrCmp(name,"s5"))
    return 21;
  if(!StrCmp(name,"s6"))
    return 22;
  if(!StrCmp(name,"s7"))
    return 23;
  if(!StrCmp(name,"s8"))
    return 24;
  if(!StrCmp(name,"s9"))
    return 25;
  if(!StrCmp(name,"s10"))
    return 26;
  if(!StrCmp(name,"s11"))
    return 27;

  if(!StrCmp(name,"t3"))
    return 28;
  if(!StrCmp(name,"t4"))
   return 29;
  if(!StrCmp(name,"t5"))
    return 30;
  if(!StrCmp(name,"t6"))
    return 31;
  return -1;
}

I64 Name2FReg(U8 *name) {
  if(!StrCmp(name,"ft0"))
    return 0;
  if(!StrCmp(name,"ft1"))
    return 1;
  if(!StrCmp(name,"ft2"))
    return 2;
  if(!StrCmp(name,"ft3"))
    return 3;
  if(!StrCmp(name,"ft4"))
    return 4;
  if(!StrCmp(name,"ft5"))
    return 5;
  if(!StrCmp(name,"ft6"))
    return 6;
  if(!StrCmp(name,"ft7"))
    return 7;
  if(!StrCmp(name,"fs0"))
    return 8;
  if(!StrCmp(name,"fs1"))
    return 9;
  if(!StrCmp(name,"fa0"))
    return 10;
  if(!StrCmp(name,"fa1"))
    return 11;
  if(!StrCmp(name,"fa2"))
    return 12;
  if(!StrCmp(name,"fa3"))
    return 13;
  if(!StrCmp(name,"fa4"))
    return 14;
  if(!StrCmp(name,"fa5"))
    return 15;
  if(!StrCmp(name,"fa6"))
    return 16;
  if(!StrCmp(name,"fa7"))
    return 17;

  if(!StrCmp(name,"fs2"))
    return 18;
  if(!StrCmp(name,"fs3"))
    return 19;
  if(!StrCmp(name,"fs4"))
    return 20;
  if(!StrCmp(name,"fs5"))
    return 21;
  if(!StrCmp(name,"fs6"))
    return 22;
  if(!StrCmp(name,"fs7"))
    return 23;
  if(!StrCmp(name,"fs8"))
    return 24;
  if(!StrCmp(name,"fs9"))
    return 25;
  if(!StrCmp(name,"fs10"))
    return 26;
  if(!StrCmp(name,"fs11"))
    return 27;

  if(!StrCmp(name,"ft8"))
    return 28;
  if(!StrCmp(name,"ft9"))
   return 29;
  if(!StrCmp(name,"ft10"))
    return 30;
  if(!StrCmp(name,"ft11"))
    return 31;
  return -1;
}

CAddrMode *PrsAddrMode(CCmpCtrl *cc,Bool flt_style=FALSE) { 
  CAddrMode *am=CAlloc(sizeof CAddrMode);
  I64 r,i;
  U8 *s;
  if(cc->token==TK_IDENT) {
    if(flt_style) {
      if(0<=(r=Name2FReg(cc->cur_str))) {
        am->type='Reg';
        am->reg=r;
        Lex(cc);
        return am;
      }
    } else {
      if(0<=(r=Name2Reg(cc->cur_str))) {
        am->type='Reg';
        am->reg=r;
        Lex(cc);
        return am;
      }
      s=cc->cur_str;
      while(*s&&StrOcc("iorw",*s++));
      if(!*s) {
        am->type='Iorw';
        am->reg=(!!StrOcc(cc->cur_str,'i'))<<3|
		(!!StrOcc(cc->cur_str,'o'))<<2|
		(!!StrOcc(cc->cur_str,'r'))<<1|
		(!!StrOcc(cc->cur_str,'w'))<<0;
	Lex(cc);
	return am;
      }
    }
  }  
  if(PrsAsmImm(cc,am)) {
    am->type='Imm';
indir:
    if(cc->token=='[') {
      Lex(cc);
      if(0<=(r=Name2Reg(cc->cur_str))) {
        am->type='Indir';
        am->reg=r;
        if(Lex(cc)!=']')
	  LexExcept(cc,"Expected a ']' here.");
        Lex(cc);
      } else
        LexExcept(cc,"Expected a register here here.");
    }
    return am;
  } else if(cc->token=='[')
    goto indir;
  Free(am);
  return NULL;
}
CHashTable *riscv_opcs=cmp.asm_hash;
CRiscVOpcode *AO(U8 *name,U32 o,U64 f3,U64 f7,U64 type,U64 r2_style=0) {
  CRiscVOpcode *opc=CAlloc(sizeof CRiscVOpcode);
  opc->str=StrNew(name);
  opc->type=HTT_OPCODE;
  opc->op_type=type;
  opc->opc=o;
  opc->f3=f3;
  opc->f7=f7;
  opc->extra=r2_style;
  HashAdd(opc,riscv_opcs);
  return opc;
}
CRiscVOpcode *APause(U8 *name,U32 o) {
  CRiscVOpcode *opc=CAlloc(sizeof CRiscVOpcode);
  opc->str=StrNew(name);
  opc->type=HTT_OPCODE;
  opc->op_type=OT_PS;
  opc->opc=o;
  HashAdd(opc,riscv_opcs);
  return opc;
}
CRiscVOpcode *AFence(U8 *name,U32 o) {
  CRiscVOpcode *opc=CAlloc(sizeof CRiscVOpcode);
  opc->str=StrNew(name);
  opc->type=HTT_OPCODE;
  opc->op_type=OT_FE;
  opc->opc=o;
  HashAdd(opc,riscv_opcs);
  return opc;
}
CRiscVOpcode *AOf(U8 *name,U32 o,U64 f3,U64 f7,U64 type,U64 r2_style=0) {
  CRiscVOpcode *opc=AO(name,o,f3,f7,type,r2_style);
  opc->is_flt_style=TRUE;
  return opc;
}
#include "Rv64OpcodeCatalog.HC"

U0 InitOpcodes() {
  I64 n,idx,probe[4],attrs,kind;
  U8 *name;
  // Use the existing host probe only to choose the historic order. Both
  // permutations use the same complete, build-time guest data.
  Bool generated=__HC_AsmRvOpcodeRow(0,probe);
  for(n=0;n<RV64_CATALOG_COUNT;n++) {
    idx=n;
    if(generated)
      idx=rv64_opcode_default_order[n];
    name=rv64_opcode_names[idx];
    attrs=rv64_opcode_attrs[idx];
    kind=rv64_opcode_kinds[idx];
    if(kind==OT_PS)
      APause(name,attrs&255);
    else if(kind==OT_FE)
      AFence(name,attrs&255);
    else if(attrs>>32)
      AOf(name,attrs&255,(attrs>>8)&255,(attrs>>16)&255,kind,(attrs>>24)&255);
    else
      AO(name,attrs&255,(attrs>>8)&255,(attrs>>16)&255,kind,(attrs>>24)&255);
  }
}
InitOpcodes;
I64 AsmOpcode(CCmpCtrl *cc,CAiwniosAOTBlob *blob) {
  I64 want,argc,ret=-1,control[3],memory[3],upper[2],ins_size=4,fixup=0,mem_fixup=0,status;
  I64 shift_count;
  Bool flt_style;
  CAsmPatch *patch;
  CAddrMode *have,*poo[4];
  CRiscVOpcode *opc;
  if(cc->token!=TK_IDENT) 
    return ret;
  opc=HashFind(cc->cur_str,riscv_opcs,HTT_OPCODE);
  if(!opc)
    return ret;
  switch(opc->op_type) {
    case OT_SC:
    case OT_R:
      want=3;
      break;
    case OT_LR:
    case OT_RS:
    case OT_R2:
      want=2;
      break;
    case OT_Il:
      want=2;
      break;
    case OT_I:
      want=3;
      break;
    case OT_S:
      want=3;
      break;
    case OT_Ss:
      want=2;
      break;
    case OT_Rs:
      want=3;
      break;
    case OT_B:
      want=3;
      break;
    case OT_U:
      want=2;
      break;
    case OT_J:
      want=2;
      break;
    case OT_PS:
      want=0;
      break;
    case OT_FE:
      want=2;
      break;
  }
  Lex(cc);
  for(argc=0;argc!=want;argc++) {
    flt_style=opc->is_flt_style;
    if(!argc) {
      if(!StrCmp("FEQ",opc->str))
	flt_style=0;
      else if(!StrCmp("FLT",opc->str))
	flt_style=0;
      else if(!StrCmp("FLE",opc->str))
	flt_style=0;
      else if(!StrCmp("FEQS",opc->str))
	flt_style=0;
      else if(!StrCmp("FLTS",opc->str))
	flt_style=0;
      else if(!StrCmp("FLES",opc->str))
	flt_style=0;
      else if(!StrCmp("FCLASS",opc->str))
	flt_style=0;
      else if(!StrCmp("FCLASSS",opc->str))
	flt_style=0;
      else if(!StrCmp("FCVTLD",opc->str))
	flt_style=0;
      else if(!StrCmp("FCVTLUD",opc->str))
	flt_style=0;
      else if(!StrCmp("FMVXD",opc->str))
	flt_style=0;
      else if(!StrCmp("FCVTWD",opc->str))
	flt_style=0;
      else if(!StrCmp("FCVTWUD",opc->str))
	flt_style=0;
    } else if(argc==1) {
      if(!StrCmp("FCVTDL",opc->str))
	flt_style=0;
      else if(!StrCmp("FCVTDLU",opc->str))
	flt_style=0;
      else if(!StrCmp("FCVTDL",opc->str))
	flt_style=0;
      else if(!StrCmp("FMVDX",opc->str))
	flt_style=0;
      else if(!StrCmp("FCVTDW",opc->str))
	flt_style=0;
      else if(!StrCmp("FCVTDWU",opc->str))
	flt_style=0;
    }
    poo[argc]=PrsAddrMode(cc,flt_style);
    if(argc+1<want) {
      if(cc->token!=',')
        LexExcept(cc,"Expected a ','.");
      Lex(cc);
    }
  }
  switch(opc->op_type) {
    case OT_SC:
      have=poo[0];
      if(have->type!='Reg')
        LexExcept(cc,"Expected a register operand.");
      have=poo[1];
      if(have->type!='Reg')
        LexExcept(cc,"Expected a register operand.");
      have=poo[2];
      if(have->type!='Indir')
        LexExcept(cc,"Expected a indirect operand.");
      ret=RISCV_R(opc->f7,poo[1]->reg,poo[2]->reg,opc->f3,poo[0]->reg,opc->opc);
      break;
    case OT_LR:
      have=poo[0];
      if(have->type!='Reg')
        LexExcept(cc,"Expected a register operand.");
      have=poo[1];
      if(have->type!='Indir')
        LexExcept(cc,"Expected a indirect operand.");
      ret=RISCV_R(opc->f7,0,poo[1]->reg,opc->f3,poo[0]->reg,opc->opc);
      break;
    case OT_Rs:
      have=poo[0];
      if(have->type!='Reg')
        LexExcept(cc,"Expected a register operand.");
      have=poo[1];
      if(have->type!='Reg')
        LexExcept(cc,"Expected a register operand.");
      have=poo[2];
      if(have->type!='Imm')
        LexExcept(cc,"Expected an immediate operand.");
      shift_count=0;
      if(have->resolved) {
        AsmRvCheckShiftCount(cc,opc,have->value);
        shift_count=have->value;
      }
      // For six-bit counts, the stored selector has bit 25 clear.
      ret=RISCV_I(shift_count|(opc->f7<<5),
                 poo[1]->reg,opc->f3,poo[0]->reg,opc->opc);
      goto imm;
    case OT_RS: //Sqrt
      for(argc=0;argc!=want;argc++) {
        have=poo[argc];
        if(have->type!='Reg')
	  LexExcept(cc,"Expected a register operand.");
      }
      ret=RISCV_I(opc->f7<<5|opc->extra,poo[1]->reg,opc->f3,poo[0]->reg,opc->opc);
      break;
    case OT_R2:
      for(argc=0;argc!=want;argc++) {
        have=poo[argc];
        if(have->type!='Reg')
	  LexExcept(cc,"Expected a register operand.");
      }
      ret=RISCV_R(opc->f7,opc->extra,poo[1]->reg,opc->f3,poo[0]->reg,opc->opc);
      break;
    case OT_R:
      for(argc=0;argc!=want;argc++) {
        have=poo[argc];
        if(have->type!='Reg')
	  LexExcept(cc,"Expected a register operand.");
      }
      ret=RISCV_R(opc->f7,poo[2]->reg,poo[1]->reg,opc->f3,poo[0]->reg,opc->opc);
      break;
    case OT_Il:
      have=poo[0];
      if(have->type!='Reg')
        LexExcept(cc,"Expected a register operand.");
      have=poo[1];
      if(have->type!='Indir')
        LexExcept(cc,"Expected an indirect operand.");
      if(opc->opc==0x03 && opc->f3<=6) {
        status=__HC_AsmRvMem(RV_MEM_I12,opc->f3,poo[0]->reg,have->reg,
                             have->value,!have->resolved,memory);
        if(!status) {
          ret=memory[0];
          ins_size=memory[1];
          mem_fixup=memory[2];
          goto imm;
        }
        if(status!=RV_MEM_RANGE)
          LexExcept(cc,"Invalid RV64 load operand.");
      }
      ret=RISCV_I(poo[1]->value,poo[1]->reg,opc->f3,poo[0]->reg,opc->opc);
      goto imm;
    case OT_I:
      have=poo[0];
      if(have->type!='Reg')
        LexExcept(cc,"Expected a register operand.");
      have=poo[1];
      if(have->type!='Reg')
        LexExcept(cc,"Expected register operand.");
      have=poo[2];
      if(have->type!='Imm')
        LexExcept(cc,"Expected a number operand.");
      ret=RISCV_I(poo[2]->value,poo[1]->reg,opc->f3,poo[0]->reg,opc->opc);
      goto imm;
    case OT_Ss:
      have=poo[0];
      if(have->type!='Reg')
        LexExcept(cc,"Expected a register operand.");
      have=poo[1];
      if(have->type!='Indir')
        LexExcept(cc,"Expected a Indirect operand.");
      if(opc->opc==0x23 && opc->f3<=3) {
        status=__HC_AsmRvMem(RV_MEM_S12,opc->f3,poo[0]->reg,have->reg,
                             have->value,!have->resolved,memory);
        if(!status) {
          ret=memory[0];
          ins_size=memory[1];
          mem_fixup=memory[2];
          goto imm;
        }
        if(status!=RV_MEM_RANGE)
          LexExcept(cc,"Invalid RV64 store operand.");
      }
      ret=RISCV_S(poo[1]->value,poo[0]->reg,opc->f3,poo[1]->reg,opc->opc);
      goto imm;
    case OT_B:
      have=poo[0];
      if(have->type!='Reg')
        LexExcept(cc,"Expected a register operand.");
      have=poo[1];
      if(have->type!='Reg')
        LexExcept(cc,"Expected register operand.");
      have=poo[2];
      if(have->type!='Imm')
        LexExcept(cc,"Expected a number operand.");
      if(opc->opc==0x63 && (opc->f3<2 || (opc->f3>=4 && opc->f3<=7))) {
        status=__HC_AsmRvControl(RV_CTRL_BRANCH13,opc->f3,poo[0]->reg,
                                 poo[1]->reg,have->value,!have->resolved,control);
        if(status)
          AsmRvControlExcept(cc,status);
        ret=control[0];
        ins_size=control[1];
        fixup=control[2];
      } else
        ret=RISCV_B(poo[2]->value,poo[0]->reg,poo[1]->reg,opc->f3,opc->opc);
      goto imm;
    case OT_U:
      have=poo[0];
      if(have->type!='Reg')
        LexExcept(cc,"Expected a register operand.");
      have=poo[1];
      if(have->type!='Imm')
        LexExcept(cc,"Expected a number operand.");
      // Never promote unpaired guest symbol arithmetic to GNU pcrel_hi.
      if(have->resolved && __HC_AsmRvUpper(opc->opc,poo[0]->reg,have->value,upper)) {
        ret=upper[0];
        ins_size=upper[1];
      } else
        ret=RISCV_U(poo[1]->value,poo[0]->reg,opc->opc);
      goto imm;
    case OT_J:
      have=poo[0];
      if(have->type!='Reg')
        LexExcept(cc,"Expected a register operand.");
      have=poo[1];
      if(have->type!='Imm')
        LexExcept(cc,"Expected a number operand.");
      if(opc->opc==0x6F) {
        status=__HC_AsmRvControl(RV_CTRL_JAL21,0,poo[0]->reg,
                                 0,have->value,!have->resolved,control);
        if(status)
          AsmRvControlExcept(cc,status);
        ret=control[0];
        ins_size=control[1];
        fixup=control[2];
      } else
        ret=RISCV_J(poo[1]->value,poo[0]->reg,opc->opc);
      goto imm;
    case OT_FE:
      have=poo[0];
      if(have->type!='Iorw')
        LexExcept(cc,"Expected an iorw operand.");
      have=poo[1];
      if(have->type!='Iorw')
        LexExcept(cc,"Expected an iorw operand.");
      ret=RISCV_FENCE(0,poo[0]->reg,poo[1]->reg,0,0,0,opc->opc);
      goto imm;
    case OT_PS:
      ret=RISCV_FENCE(0,1,0,0,0,0,opc->opc);
imm:
      for(argc=0;argc!=want;argc++) {
        have=poo[argc];
        if(have->type=='Imm'||have->type=='Indir') {
	  if(!have->resolved) {
	    patch=CAlloc(sizeof CAsmPatch);
	    patch->opcode=opc;
	    MemCpy(patch->args,poo,want*sizeof(CAddrMode*));
	    patch->imm=have;
	    patch->addr=blob->len;
            if(fixup || mem_fixup) {
              patch->control_fixup=fixup;
              patch->mem_fixup=mem_fixup;
              patch->sz=ins_size;
            }
	    QueIns(patch,blob->asm_patches);
	    break;
	  }
        }
      }
      break;
  } 
  if(ret!=-1)
    AddBytesToBuf(&blob->data,&blob->len,ins_size,&ret);
  return ret;
}

I64 AsmOpcode0(CAiwniosAOTBlob *blob,CRiscVOpcode *opc,CAddrMode **poo) {
  I64 want,argc,ret=-1;
  CAsmPatch *patch;
  switch(opc->op_type) {
    case OT_LR:
      ret=RISCV_R(opc->f7,0,poo[1]->reg,opc->f3,poo[0]->reg,opc->opc);
      break;
    case OT_R:
      ret=RISCV_R(opc->f7,poo[2]->reg,poo[1]->reg,opc->f3,poo[0]->reg,opc->opc);
      break;
    case OT_Il:
      ret=RISCV_I(poo[1]->value,poo[1]->reg,opc->f3,poo[0]->reg,opc->opc);
      break;
    case OT_I:
      ret=RISCV_I(poo[2]->value,poo[1]->reg,opc->f3,poo[0]->reg,opc->opc);
      break;
    case OT_Rs:
      // The late expression is range-checked before re-encoding.
      ret=RISCV_I(poo[2]->value|(opc->f7<<5),poo[1]->reg,opc->f3,poo[0]->reg,opc->opc);
      break;
    case OT_Ss:
      ret=RISCV_S(poo[1]->value,poo[0]->reg,opc->f3,poo[1]->reg,opc->opc);
      break;
    case OT_B:
      ret=RISCV_B(poo[2]->value,poo[0]->reg,poo[1]->reg,opc->f3,opc->opc);
      break;
    case OT_U:
      ret=RISCV_U(poo[1]->value,poo[0]->reg,opc->opc);
      break;
    case OT_J:
      ret=RISCV_J(poo[1]->value,poo[0]->reg,opc->opc);
      break;
    case OT_FE:
      ret=RISCV_FENCE(0,poo[0]->reg,poo[1]->reg,0,0,0,opc->opc);
      break;
    case OT_PS:
      ret=RISCV_FENCE(0,1,0,0,0,0,opc->opc);
      break;
  } 
  return ret;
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
  CAddrMode *tmp_mode;
  CAsmPatch *patch,*next_patch;
  QueInit(asm_patches);
  QueInit(to_fill);
  ret_blob=CAlloc(sizeof CAiwniosAOTBlob);
  ret_blob->to_fill=to_fill;
  ret_blob->asm_patches=asm_patches;
  ret_blob->len=0;  
  ret_blob->data=buf;
enter:
  if(AsmOpcode(cc,ret_blob)>=0) {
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
	  tmp_mode=CAlloc(sizeof CAddrMode);
	  PrsAsmImm(cc,tmp_mode);
	  if(tmp_mode->resolved) {
	    tmp=tmp_mode->value;
	    AddBytesToBuf(&ret_blob->data,&ret_blob->len,sz,&tmp);
	    AddrModeDel(tmp_mode);
	  } else {
	    patch=CAlloc(sizeof CAsmPatch);
	    patch->imm=tmp_mode;
	    patch->addr=ret_blob->len;
	    patch->sz=sz;
	    QueIns(patch,asm_patches);
	    tmp=0;
	    AddBytesToBuf(&ret_blob->data,&ret_blob->len,sz,&tmp);
	  }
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
  } else if(cc->token==';') {
    Lex(cc);
  } else {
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
