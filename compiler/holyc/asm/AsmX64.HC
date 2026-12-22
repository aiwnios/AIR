//Include UAsmX64.HC first

//Private PrsAsmBlk flag: AsmBuf has no CIR consumer for the raw blob.
#define X86_ASMF_RAW_BUFFER 256

//	TODO
// * DIL
// * JMP I8 rel

U0 AiwniosAOTBlobDel(CAiwniosAOTBlob *b) {
  QueDel(b->asm_patches);
  QueDel(b->to_fill);
  Free(b->asm_patches);
  Free(b->to_fill);
  Free(b->data);
  Free(b);
}
#define X86MT_REG 1
#define X86MT_INDIR 2
#define X86MT_IMM 3
#ifdef AIWN_HAVE_HOLYC_X64_ROWS
#define X86MT_YMM 4 // Only recognized for an admitted native VEX candidate.
#endif
class CX86AddrMode {
  I8 type;
  I8 scale;
  I8 idx;
  I8 seg;
  union {
    I8 r;
    I8 base;
  }
  I8 short_addr;
  union {
    I8 is_upper_reg; // Direct byte register.
    U8 index_reg_type; // Actual index class of an indirect operand.
  };
  I8 operand_sz;
  U8 reg_type; // Direct register type, or the memory base's register type.
#ifdef AIWN_HAVE_HOLYC_X64_ENCODE
  Bool one_local_symbol; //Normalized operand: a single pending local label.
#endif
  union {
    I64 off;
    I64 imm;
 }
  CCodeMisc *label;
  CAsmUndefHash *local_asm_undef_hash;
  CAsmUndefHash *glbl_asm_undef_hash;
  I64 (*machine_code)();
  //Defined-symbol name captured by value in the expression parser; needed to
  //key AOT IET relocations (undefined symbols use the undef-hash chain).
  U8 sym_name[64];
  //Explicit [RIP+label+signed_addend] operand retained for AIR/AsmBuf.
  Bool is_rip_sym;
  U8 rip_sym[256];
};
U0 X86AddrModeDel(CX86AddrMode *md) {
  if(md->local_asm_undef_hash)
    LinkedLstDel(md->local_asm_undef_hash);
  if(md->glbl_asm_undef_hash)
    LinkedLstDel(md->glbl_asm_undef_hash);
  Free(md->machine_code);
  Free(md);
}
class CAsmPatch:CQue  {
  CX86AddrMode *imm;
  I64 sz;
  I64 rip;
  Bool is_rel;
  Bool is_rip_sym;
  I64 rel_bias;
};
Bool PrsAsmImm(CCmpCtrl *cc,CX86AddrMode *arg)
{
  I64 old_flags=cc->flags,nk;
  U8 old_sym_name[64];
  arg->local_asm_undef_hash=NULL;
  arg->glbl_asm_undef_hash=NULL;
  arg->sym_name[0]=0;
  for(nk=0;nk<64;nk++) old_sym_name[nk]=aiwn_asm_sym_name[nk];
  aiwn_asm_sym_name[0]=0;
  cc->asm_undef_hash=NULL;
  cc->abs_cnts=0;
  cc->flags&=~(CCF_UNRESOLVED+CCF_LOCAL);
  cc->flags|=CCF_ASM_EXPRESSIONS;
#ifdef AIWN_HAVE_HOLYC_X64_ENCODE
  arg->machine_code=LexExpression2BinEx(cc,NULL,NULL,&arg->one_local_symbol);
  if (!arg->machine_code)
#else
  if (!IsLexExpression2Bin(cc,&arg->machine_code))
#endif
    LexSkipEol(cc);
  else {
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
      //AOT: do not evaluate a symbol thunk at parse time; the address is not
      //known until module load.  The captured name keys the IET entry.
      //In AOT, skip thunks only for SYMBOL expressions (addresses resolved at
      //load via IET).  CONSTANT expressions must still be evaluated or their
      //immediates get zeroed (e.g. MOV RAX,77 --&gt; MOV RAX,0).
      if(cc->flags&CCF_AOT_COMPILE &&
         (cc->asm_undef_hash||aiwn_asm_sym_name[0])) {
        arg->glbl_asm_undef_hash=cc->asm_undef_hash;
        cc->asm_undef_hash=NULL;
        arg->imm=0;
        //Keep machine_code: X86EncodeOpcode only emits a CAsmPatch for an
        //immediate operand when it is non-NULL.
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
  }
  for(nk=0;nk<64;nk++) arg->sym_name[nk]=aiwn_asm_sym_name[nk];
  for(nk=0;nk<64;nk++) aiwn_asm_sym_name[nk]=old_sym_name[nk];
  cc->flags=old_flags;
  return TRUE;
}

#ifdef AIWN_HAVE_HOLYC_X64_ROWS
I64 AsmYmmNumber(CCmpCtrl *cc) {
  U8 *s=cc->cur_str;
  // Do not reserve guest names: existing symbols keep their meaning.
  if(cc->hash_entry||cc->local_var_entry||StrNCmp(s,"YMM",3)) return -1;
  I64 n=s[3]-'0';
  if(n<0||n>9) return -1;
  if(n==1&&'0'<=s[4]<='5'&&!s[5]) return 10+s[4]-'0';
  if(s[4]) return -1;
  return n;
}

Bool AsmYmmBeforeComma(CCmpCtrl *cc) {
  // At the two positions shared with old opcode rows, an unbound name
  // can still be a forward symbol, e.g. YMM0[RAX]. Only take the new
  // register spelling when a comma is already visible in this fragment.
  // Never consume a token, cross include buffers, or replay a directive.
  if(!(cc->flags&CCF_USE_LAST_U16)) return FALSE;
  I64 ch=cc->last_U16;
  U8 *p=cc->cur_buf_ptr;
  while(ch==' '||ch=='\t'||ch=='\r'||ch=='\n') {
    if(!p||!(ch=*p++)) return FALSE;
  }
  return ch==',';
}
#endif
CX86AddrMode *PrsX86AddrMode(CCmpCtrl *cc,Bool native_vex=FALSE,Bool legacy_arg=FALSE) {
  CX86AddrMode *mode=CAlloc(sizeof CX86AddrMode);
  CHashReg *rg;
  I64 (*machine_code)(),cur_i64,rip_len;
  Bool had_pre_disp=FALSE,rip_neg;
  U8 *rip_name;
  mode->scale=-1;
  mode->type=-1;
  mode->idx=-1;
  mode->base=-1;
  mode->r=-1;
  mode->short_addr=-1; //Will be set later
  mode->operand_sz=-1;
  mode->seg=-1;
  mode->imm=0;
  mode->label=NULL;
  if(cc->token==TK_IDENT) {
    if(cc->hash_entry&&cc->hash_entry->type&(HTT_CLASS|HTT_INTERNAL_TYPE)) {
      mode->operand_sz=cc->hash_entry(CHashClass*)->size;
      Lex(cc);
      goto indir;
    }
    if(cc->hash_entry&&cc->hash_entry->type&HTT_REG) {
      rg=cc->hash_entry;
      Lex(cc);
      if(cc->token==':') {
        Lex(cc);
        if(rg->reg_type!=REGT_SEG) {
	  Free(mode);
	  LexExcept(cc,"Expected a segment register at");
        }
        mode->seg=rg->reg_num;
        goto indir;
      }
      mode->r=rg->reg_num;
      mode->reg_type=rg->reg_type;
      if(rg->reg_type==REGT_R8 && rg->str && rg->str[0] && rg->str[1]=='H' && !rg->str[2])
        mode->is_upper_reg=TRUE;
      mode->type=X86MT_REG;
      goto ret;
    }
#ifdef AIWN_HAVE_HOLYC_X64_ROWS
    if(native_vex&&(cur_i64=AsmYmmNumber(cc))>=0&&
       (!legacy_arg||AsmYmmBeforeComma(cc))) {
      mode->r=cur_i64;
      mode->type=X86MT_YMM;
      Lex(cc);
      goto ret;
    }
#endif
  }
indir:
  if(cc->token=='[') {
    Lex(cc);
    mode->type=X86MT_INDIR;
    if(cc->token==TK_IDENT&&!StrCmp(cc->cur_str,"RIP")) {
      if(had_pre_disp||mode->seg!=-1) {
        Free(mode);
        LexExcept(cc,"Invalid prefix on RIP-relative operand at ");
      }
      if(Lex(cc)!='+') {
        Free(mode);
        LexExcept(cc,"Expected '+' after RIP at ");
      }
      if(Lex(cc)!=TK_IDENT||!StrCmp(cc->cur_str,"RIP")||
         (cc->hash_entry&&cc->hash_entry->type&(HTT_REG|HTT_OPCODE|HTT_ASM_KEYWORD|HTT_KEYWORD|HTT_CLASS|HTT_INTERNAL_TYPE))) {
        Free(mode);
        LexExcept(cc,"Expected label after RIP+ at ");
      }
      if(!StrNCmp("@@",cc->cur_str,2))
        rip_name=MStrPrint("%d.%s",cc->asm_local_scope,cc->cur_str);
      else
        rip_name=StrNew(cc->cur_str);
      rip_len=StrLen(rip_name);
      if(!rip_len||rip_len>=256) {
        Free(rip_name);
        Free(mode);
        LexExcept(cc,"RIP-relative label name too long at ");
      }
      MemCpy(mode->rip_sym,rip_name,rip_len+1);
      Free(rip_name);
      Lex(cc);
      mode->off=0;
      if(cc->token=='+'||cc->token=='-') {
        rip_neg=cc->token=='-';
        if(Lex(cc)!=TK_I64) {
          Free(mode);
          LexExcept(cc,"Expected integer addend in RIP-relative operand at ");
        }
        if(cc->cur_i64<0||cc->cur_i64>0x4000000000000000) {
          Free(mode);
          LexExcept(cc,"Asm RIP-relative disp out of range at ");
        }
        if(rip_neg) mode->off=-cc->cur_i64;
        else mode->off=cc->cur_i64;
        Lex(cc);
      }
      if(cc->token!=']') {
        Free(mode);
        LexExcept(cc,"Expected a ']' at ");
      }
      Lex(cc);
      mode->base=REG_RIP;
      mode->idx=-1;
      mode->scale=-1;
      mode->short_addr=0;
      mode->is_rip_sym=TRUE;
      goto ret;
    }
indir_loop:
    switch(cc->token) {
      case ']':
        Lex(cc);
        break;
      default:
        goto check_imm;
      case TK_IDENT:
        if(cc->hash_entry&&cc->hash_entry->type&HTT_REG) {
	  rg=cc->hash_entry;
	  Lex(cc);
	  if(cc->token=='+') {
	    Lex(cc);
	    if(mode->base==-1) {
	      mode->base=rg->reg_num;
	      mode->reg_type=rg->reg_type;
	    } else if(mode->idx==-1) {
	      mode->idx=rg->reg_num;
	      mode->index_reg_type=rg->reg_type;
	    } else {
	      Free(mode);
	      LexExcept(cc,"Already has a base/index.");
	    }
addr_reg_chk:
	    if(rg->reg_type==REGT_R64) {
	      if(mode->short_addr==1) {
	        Free(mode);
	        LexExcept(cc,"Both address registers must be the same size.");
	      }
	      mode->short_addr=0;
	    } else if(rg->reg_type==REGT_R32) {
	      if(mode->short_addr==0) {
	        Free(mode);
	        LexExcept(cc,"Both address registers must be the same size.");
	      }	      
	      mode->short_addr=1;
	    } else if(mode->short_addr==1) {
	      Free(mode);
	      LexExcept(cc,"Invalid address register.");
	    }
	    mode->short_addr=rg->reg_type==REGT_R32;
	  } else if(cc->token=='*') {
	    if(mode->idx!=-1) {
	      Free(mode);
	      LexExcept(cc,"Already has a index.");
	    }
	    Lex(cc);
	    if(cc->token!=TK_I64) {
idx_fail:
	      Free(mode);
	      LexExcept(cc,"Expected an index value of 1/2/4/8.");
	    }
	    cur_i64=cc->cur_i64;
set_idx:
	    switch(cur_i64) {
	      case 1:
	      case 2:
	      case 4:
	      case 8:
	        mode->scale=cc->cur_i64;
	        mode->idx=rg->reg_num;
	        mode->index_reg_type=rg->reg_type;
	        Lex(cc);
	        goto addr_reg_chk;
	      default:
	        goto idx_fail;
	    }
	  } else {
	    mode->short_addr=rg->reg_type==REGT_R32;
	    if(mode->base==-1) {
	      mode->base=rg->reg_num;
	      mode->reg_type=rg->reg_type;
	    } else if(mode->idx==-1) {
	      mode->idx=rg->reg_num;
	      mode->index_reg_type=rg->reg_type;
	    } else {
	      Free(mode);
	      LexExcept(cc,"Only 2 indirect registers allowed at");
	    }
	  }
        } else 
	  goto check_imm;
        goto indir_loop;
      case TK_I64: 
        cur_i64=cc->cur_i64;
        LexPush(cc);
        if(Lex(cc)=='*')
	  if(Lex(cc)==TK_IDENT&&cc->hash_entry&&cc->hash_entry->type&HTT_REG) {
	    rg=cc->hash_entry;
	    LexPopNoRestore(cc);
	    Lex(cc);
	    goto indir_loop;
	  }
        LexPopRestore(cc);
//Restore token too
        cc->cur_i64=cur_i64;
        cc->token=TK_I64;
check_imm:
        PrsAsmImm(cc,mode);
        if(cc->token!=']') {
exp_indir_end:
	  Free(mode);
	  LexExcept(cc,"Expected a ']'.");
        }
        goto indir_loop;
    }
    goto ret;
  }
  if(mode->type==-1) {
//Check for immdiate
    mode->type=X86MT_IMM;
    PrsAsmImm(cc,mode);
    if(cc->token=='[') {
      had_pre_disp=TRUE;
      goto indir;
    }
    goto ret;
  }
  if(mode->type==-1) {
    Free(mode);
    mode=NULL;
    goto ret;
  }
ret:
  //TempleOS pushed arguments at SF_ARG1..SF_ARGn ([RBP+0x10..]), whereas
  //Aiwnios uses the host ABI (SysV/Win64 register args).  Warn on constant
  //positive [RBP+disp] (>= SF_ARG1) dereferences so legacy inline asm isn't
  //silently miscompiled; negative offsets (locals), &local[RBP], [RBP], and
  //[RBP+8] (saved RBP/RIP) are unaffected.
  if(mode && mode->type==X86MT_INDIR && !mode->short_addr &&
     !mode->machine_code && !mode->local_asm_undef_hash &&
     !mode->glbl_asm_undef_hash && !mode->sym_name[0] &&
     (mode->base==REG_RBP || (mode->idx==REG_RBP && mode->scale<=1)) &&
     mode->off>=SF_ARG1)
    LexWarn(cc,"SF_ARGn / positive [RBP+disp] in inline asm (Aiwnios uses host ABI, not TempleOS stack args) at ");
  return mode;
}
// CX86Opcode (and the generated opcode table) come from UAsmX64.HC, which
// must be included first.  Keeping one definition avoids layout drift
// between the assembler and the disassembler.
Bool ModeMatch(U16 md,CX86AddrMode *mode,I64 mem_sz,Bool mem_only=FALSE) {
  switch(md.u8[0]) {
    case X86_OPERAND_R8:
r8:
      if(mem_only) return FALSE;
      if(mode->type==X86MT_REG)
        if(mode->reg_type==REGT_R8)
	  goto pass;
      return FALSE;
    case X86_OPERAND_R16:
r16:
      if(mem_only) return FALSE;
      if(mode->type==X86MT_REG)
        if(mode->reg_type==REGT_R16)
	  goto pass;
      return FALSE;
    case X86_OPERAND_R32:
r32:
      if(mem_only) return FALSE;
      if(mode->type==X86MT_REG)
        if(mode->reg_type==REGT_R32)
	  goto pass;
      return FALSE;
    case X86_OPERAND_R64:
r64:
      if(mem_only) return FALSE;
      if(mode->type==X86MT_REG)
        if(mode->reg_type==REGT_R64)
	  goto pass;
      return FALSE;
    case X86_OPERAND_RM8:
      if(mode->type==X86MT_INDIR)
        if(mode->operand_sz==1||mode->operand_sz==-1)
	  goto pass;
      if(mem_only) return FALSE;
      goto r8;
    case X86_OPERAND_RM16:
      if(mode->type==X86MT_INDIR)
        if(mode->operand_sz==2||mode->operand_sz==-1)
	  goto pass;
      if(mem_only) return FALSE;
      goto r16;
    case X86_OPERAND_RM32:
      if(mode->type==X86MT_INDIR)
        if(mode->operand_sz==4||mode->operand_sz==-1)
	  goto pass;
      if(mem_only) return FALSE;
      goto r32;
    case X86_OPERAND_RM64:
      if(mode->type==X86MT_INDIR)
        if(mode->operand_sz==8||mode->operand_sz==-1)
	  goto pass;
      if(mem_only) return FALSE;
      goto r64;
    case X86_OPERAND_IMM8:
      if(mem_only) return FALSE;
      if(mode->type==X86MT_IMM)
        if(I8_MIN<=mode->imm<=I8_MAX)
	  goto pass;
      return FALSE;
    case X86_OPERAND_IMM16:
      if(mem_only) return FALSE;
      if(mode->type==X86MT_IMM)
        if(I16_MIN<=mode->imm<=I16_MAX)
	  goto pass;
      return FALSE;
    case X86_OPERAND_IMM32:
      if(mem_only) return FALSE;
      if(mode->type==X86MT_IMM)
        if(I32_MIN<=mode->imm<=I32_MAX)
	  goto pass;
      return FALSE;
    case X86_OPERAND_IMM64:
      if(mem_only) return FALSE;
      if(mode->type==X86MT_IMM)
        goto pass;
      return FALSE;
    case X86_OPERAND_CONST_R8:
      if(mem_only) return FALSE;
      if(mode->type==X86MT_REG)
        if(mode->reg_type==REGT_R8
	      &&mode->r==md.u8[1])
	  goto pass;
      return FALSE;
    case X86_OPERAND_CONST_R16:
      if(mem_only) return FALSE;
      if(mode->type==X86MT_REG)
        if(mode->reg_type==REGT_R16
	      &&mode->r==md.u8[1])
	  goto pass;
      return FALSE;
    case X86_OPERAND_CONST_R32:
      if(mem_only) return FALSE;
      if(mode->type==X86MT_REG)
        if(mode->reg_type==REGT_R32
	      &&mode->r==md.u8[1])
	  goto pass;
      return FALSE;
    case X86_OPERAND_CONST_R64:
      if(mem_only) return FALSE;
      if(mode->type==X86MT_REG)
        if(mode->reg_type==REGT_R64
	      &&mode->r==md.u8[1])
	  goto pass;
      return FALSE;
    case X86_OPERAND_VVVV:
//VEX.vvvv holds a general-purpose register operand that is not part of
//ModRM; it takes the same forms as Rx.
      goto rx;
    case X86_OPERAND_Rx:
rx:
      if(mem_only) return FALSE;
      if(mode->type==X86MT_REG) {
        switch(mode->reg_type) {
	  case REGT_R16:
	    if(mem_sz!=2) return FALSE;
	    goto pass;
	  case REGT_R32:
	    if(mem_sz!=4) return FALSE;
	    goto pass;
	  case REGT_R64:
	    if(mem_sz!=8) return FALSE;
	    goto pass;
        }
      }
      return FALSE;
    case X86_OPERAND_RMx:
      if(mode->type==X86MT_INDIR) {
        if(mode->operand_sz==mem_sz||mode->operand_sz==-1) {
	  goto pass;
	}
      }
      if(mem_only) return FALSE;
      goto rx;
    case X86_OPERAND_CONST_IMM:
      if(mem_only) return FALSE;
      if(mode->type==X86MT_IMM)
        if(mode->imm==md.u8[1])
	  goto pass;
      return FALSE;
    case X86_OPERAND_IMMx:
      if(mem_only) return FALSE;
      if(mode->type==X86MT_IMM) {
        switch(mem_sz) {
	  case 8:
	  case 4:
	    if(I32_MIN<=mode->imm<=I32_MAX)
	      goto pass;
	  case 2:
	    if(I16_MIN<=mode->imm<=I16_MAX)
	      goto pass;
        } 
      }
      return FALSE;
    case X86_OPERAND_CONST_Rx:
      if(mem_only) return FALSE;
      if(mode->type==X86MT_REG)
        switch(mode->reg_type) {
	case REGT_R16:
	case REGT_R32:
	case REGT_R64:
        if(mode->r==md.u8[1])
	  return TRUE;
	}
      return FALSE;
    case X86_OPERAND_RXMM:
rxmm:
      if(mem_only) return FALSE;
      if(mode->type==X86MT_REG)
        if(mode->reg_type==REGT_XMM)
	  goto pass;
      return FALSE;
    case X86_OPERAND_RMXMM:
    case X86_OPERAND_RMXMM128:
      if(mode->type==X86MT_INDIR)
        if(mode->operand_sz==16||mode->operand_sz==-1)
	  goto pass;
      if(mem_only) return FALSE;
      goto rxmm;
    case X86_OPERAND_RMXMM64:
      if(mode->type==X86MT_INDIR)
        if(mode->operand_sz==8||mode->operand_sz==-1)
	  goto pass;
      if(mem_only) return FALSE;
      goto rxmm;
    case X86_OPERAND_RMXMM32:
      if(mode->type==X86MT_INDIR)
        if(mode->operand_sz==4||mode->operand_sz==-1)
	  goto pass;
      if(mem_only) return FALSE;
      goto rxmm;
    case X86_OPERAND_RMMM:
      if(mode->type==X86MT_INDIR)
        goto pass;
      if(mem_only) return FALSE;
      goto rmm;
    case X86_OPERAND_RMM:
rmm:
      if(mem_only) return FALSE;
      if(mode->type==X86MT_REG)
        if(mode->reg_type==REGT_MM)
	  goto pass;
      return FALSE;
    case X86_OPERAND_FR:
    case X86_OPERAND_STi:
fr:
      if(mem_only) return FALSE;
      if(mode->type==X86MT_REG)
        if(mode->reg_type==REGT_FSTK)
	  goto pass;
      return FALSE;
    case X86_OPERAND_REL8:
/*
      if(mode->type==X86MT_IMM)
        goto pass;
*/
      return FALSE;
    case X86_OPERAND_REL32:
      if(mode->type==X86MT_IMM)
        goto pass;
      return FALSE;
    case X86_OPERAND_M8:
      if(mode->type==X86MT_INDIR)
        if(mode->operand_sz==1||mode->operand_sz==-1)
	  goto pass;
      return FALSE;
    case X86_OPERAND_M16:
      if(mode->type==X86MT_INDIR)
        if(mode->operand_sz==2||mode->operand_sz==-1)
	  goto pass;
      return FALSE;
    case X86_OPERAND_M32:
      if(mode->type==X86MT_INDIR)
        if(mode->operand_sz==4||mode->operand_sz==-1)
	  goto pass;
      return FALSE;
    case X86_OPERAND_M64:
      if(mode->type==X86MT_INDIR)
        if(mode->operand_sz==8||mode->operand_sz==-1)
	  goto pass;
      return FALSE;
    case X86_OPERAND_M80:
      if(mode->type==X86MT_INDIR)
        if(mode->operand_sz==10||mode->operand_sz==-1)
	  goto pass;
      return FALSE;
    case X86_OPERAND_ST0:
      if(mem_only) return FALSE;
      if(mode->type==X86MT_REG)
        if(mode->reg_type==REGT_FSTK&&mode->r==0)
	  goto pass;
      return FALSE;
    case X86_OPERAND_FRM32:
      if(mode->type==X86MT_INDIR)
        if(mode->operand_sz==4||mode->operand_sz==-1)
	  goto pass;
      if(mem_only) return FALSE;
      goto fr;
    case X86_OPERAND_FRM64:
      if(mode->type==X86MT_INDIR)
        if(mode->operand_sz==8||mode->operand_sz==-1)
	  goto pass;
      if(mem_only) return FALSE;
      goto fr;
    case X86_OPERAND_Mx:
      if(mode->type==X86MT_INDIR)
        if(mode->operand_sz==mem_sz||mode->operand_sz==-1)
	  goto pass;
      return FALSE;
    case X86_OPERAND_SREG:
      if(mode->type==X86MT_REG)
        if(mode->reg_type==REGT_SEG)
	  goto pass;
      if(mem_only) return FALSE;
      return FALSE;
    case X86_OPERAND_MOFF8:
      if(mode->type==X86MT_INDIR)
        if(mode->operand_sz==1||mode->operand_sz==-1)
	  if(mode->base==-1&&
	        mode->idx==-1)
	    goto pass;
      return FALSE;
    case X86_OPERAND_MOFFx:
      if(mode->operand_sz!=mem_sz&&mode->operand_sz!=-1)
        return FALSE;
      if(mode->type==X86MT_INDIR)
        if(mode->base==-1&&
	      mode->idx==-1)
	  goto pass;
      return FALSE;
    case X86_OPERAND_EXT:
      if(mem_only) return FALSE;
      return FALSE;
    case X86_OPERAND_RMMM64:
      if(mode->type==X86MT_INDIR)
        if(mode->operand_sz==8||mode->operand_sz==-1)
	  goto pass;
      goto rmm;
    default:
      throw('AsmItrn');
  }
pass:
  return TRUE;
}
Bool OpcodePassesModes(CX86Opcode *opc,CX86AddrMode **modes,I64 seg_size) {
  I64 a=0,mem_sz,mask,idx;
  //Hard architectural filter from the curated CSV `mode` column:
  //X86_MODF_NOT64 (e.g. INTO) is invalid in long mode.  OP16/OP32 rows are
  //handled by 0x66 prefix adjustment in X86EncodeOpcode, not rejection.
  if(seg_size==64&&opc->mode==X86_MODF_NOT64) return FALSE;
  //Rows flagged X86_OPCF_REXW require REX.W and are 64-bit-only.
  if(seg_size!=64&&(opc->flags&X86_OPCF_REXW)) return FALSE;
  // Rows such as 0F 1F /0 are useful for disassembly, but without an
  // explicit r/m operand there is no ModR/M to emit. Bare NOP uses 0x90.
  if(!opc->arity) return !(opc->flags&X86_OPCF_MODRM);
//Start at 16 bits,multiply to 32,then 64
  for(mem_sz=2;mem_sz<=8;mem_sz*=2) {
    a=0;
    for(idx=0;opc->operands[idx].u8[0];idx++) {
      if(opc->operands[idx].u8[0]==X86_OPERAND_EXT) goto nxt_arg;
      if(a>=opc->arity) break;
      if(ModeMatch(opc->operands[idx],modes[a],mem_sz)) {
	a++;
	goto nxt_arg;
      }
      break;
nxt_arg:;
    }
    if(a==opc->arity)
      return TRUE;
  }
  return FALSE;
}
//16-bit address-form ModRM (no SIB): [BX+SI],[BX+DI],[BP+SI],[BP+DI],
//[SI],[DI],disp16,[BX] for rm=0..7.  Returns -1 for an unrepresentable form.
//x86 reg numbers: BX=3,BP=5,SI=6,DI=7.
I64 EncodeSib16(U8 *to,I64 r,I64 s,I64 i,I64 b,I64 off=0,I64 *_disp_sz=NULL) {
  return __HC_AsmAddr16(to,r,i,b,off,_disp_sz);
}
//Returns error code
I64 EncodeSib(U8 *to,I64 r,I64 s,I64 i,I64 b,I64 off=0,I64 *_disp_sz=NULL) {
  I64 disp_sz=0;
  I64 modrm=-1;
  I64 sib=-1;
  if(b==REG_RIP) {
    disp_sz=4;
    modrm=0b101|r<<3;
    goto fin;
  }
  if(b==-1&&i!=-1) {
    disp_sz=4;
    modrm=0b00000100|(r&0b111)<<3;
    switch(s) {
      case -1:
      case 1: sib=0b00000101|((i&0b111)<<3); break;
      case 2: sib=0b01000101|((i&0b111)<<3); break;
      case 4: sib=0b10000101|((i&0b111)<<3); break;
      case 8: sib=0b11000101|((i&0b111)<<3); break;
    }
    goto fin;
  }
  if(i==-1&&b==-1) {
    disp_sz=4;
    modrm=0b00000100|((r&0b111)<<3);
    sib=0b00100101;
    goto fin;
  }
  if(b==REG_RSP&&i==-1) {
    sib=0b00100100;
    // Preserve the historic disp32 form even when disp0/disp8 would fit.
    modrm=0b10000100|(r&0b111)<<3;
    disp_sz=4;
    goto fin;
  }
  if(!off&&i==-1) {
    if(b&0b111==0b100) {
      modrm=0b01000101|((r&0b111)<<3);
      sib=0b00100000|(b&0b111);
      goto fin;
    } else if(b&0b111==0b101) {
      disp_sz=1;
      modrm=0b01000101|((r&0b111)<<3);
      goto fin;
    }
    modrm=(b&0b111)|((r&0b111)<<3);
    goto fin;
  }
  if(i==-1) {
    if(I8_MIN<=off<=I8_MAX) {
      disp_sz=1;
      modrm=0b01000000;
    } else {
      disp_sz=4;
      modrm=0b10000000;
    }
    if(b&0b111==0b100) {
      modrm=0b01000101|((r&0b111)<<3);
      sib=0b00100000|(b&0b111);
      goto fin;
    }
    modrm|=(b&0b111)|((r&0b111)<<3);
    goto fin;
  }
  if(i!=-1||b!=-1) {
    switch(s) {
      case -1:
      case 1: sib=0b00000000; break;
      case 2: sib=0b01000000; break;
      case 4: sib=0b10000000; break;
      case 8: sib=0b11000000; break;
    }
    if((b==REG_RBP||b==13)&&I8_MIN<=off<=I8_MAX) {
      disp_sz=1;
      modrm=0b01000100|(r&0b111)<<3;
      sib|=(b&0b111)|((i&0b111)<<3);
      goto fin;
    } else if(!(b==REG_RBP||b==13)&&!off) {
      modrm=0b00000100|(r&0b111)<<3;
      sib|=(b&0b111)|((i&0b111)<<3);
      goto fin;
    }
    sib|=(b&0b111)|((i&0b111)<<3);
    if(I8_MIN<=off<=I8_MAX) {
      disp_sz=1;
      modrm=0b01000100|((r&0b111)<<3);
      goto fin;
    } else {
      disp_sz=4;
      modrm=0b10000100|((r&0b111)<<3);
      goto fin;
    }
    goto fin;
  }
  throw('AsmItrn');
fin:
  if(to) *to++=modrm;
  if(to&&sib!=-1) *to++=sib;
  switch(disp_sz) {
    case 0:
      if(off) return -1;
      break;
    case 1:
      if(!(I8_MIN<=off<=I8_MAX)) return -1;
      if(to)
        *to++=off;
      break;
    case 4:
      if(!(I32_MIN<=off<=I32_MAX)) return -1;
      if(to) {
        to(U32*)[0]=off;
        to+=4;       
      }
      break;
  }
  if(_disp_sz) *_disp_sz=disp_sz;
  return 1+(sib!=-1)+disp_sz;
}
#ifdef AIWN_HAVE_HOLYC_X64_ENCODE
I64 AsmTryAirLocalBranch(I64 rip,CX86Opcode *opc,CX86AddrMode **modes,U8 *to,CQue *asm_patches,I64 seg_size) {
  // Select an exact legacy near row, not a byte-writing recipe. The parser
  // keeps the source, scope and expression; AIR owns size, bytes and fixup.
  if(seg_size!=64 || opc->arity!=1 || opc->flags || opc->pf!=-1 ||
     opc->so!=-1 || opc->vex!=-1 || opc->operands[0].u8[0]!=X86_OPERAND_REL32 ||
     opc->operands[1].u8[0] || modes[0]->type!=X86MT_IMM ||
     !modes[0]->local_asm_undef_hash || modes[0]->glbl_asm_undef_hash ||
     !modes[0]->machine_code) return 0;
  I64 branch=-1;
  if(opc->_0f==-1) {
    if(opc->po==0xe8) branch=AIR_X64_ASM_CALL_NEAR;
    if(opc->po==0xe9) branch=AIR_X64_ASM_JMP_NEAR;
  } else if(opc->_0f==0x0f && 0x80<=opc->po<=0x8f)
    branch=opc->po-0x80; //Numeric condition from the selected table row.
  if(branch<0) return 0;
  I64 fixup[4],air_size,capacity=0;
  if(to) capacity=15;
  air_size=__HC_AsmX64Branch(to,capacity,fixup,asm_patches!=NULL,branch);
  if(air_size<=0 || fixup[2]!=AIR_X64_ASM_REL32 ||
     fixup[0]+fixup[1]!=air_size || fixup[3]!=-fixup[1]) return 0;
  if(asm_patches) {
    CAsmPatch *rel_patch=CAlloc(sizeof CAsmPatch);
    rel_patch->imm=MAlloc(sizeof CX86AddrMode);
    rel_patch->rip=rip+fixup[0];
    rel_patch->sz=fixup[1];
    rel_patch->is_rel=TRUE;
    MemCpy(rel_patch->imm,modes[0],sizeof CX86AddrMode);
    QueIns(rel_patch,asm_patches);
    // Same ownership transfer as the legacy relative-operand fallback.
    MemSet(modes[0],0,sizeof(CX86AddrMode));
  }
  return air_size;
}
I64 AsmTryAirRipMem(I64 rip,CX86Opcode *first_opc,CX86AddrMode **modes,I64 arg_cnt,U8 *to,CQue *asm_patches) {
  if(arg_cnt!=2||!modes[0]||!modes[1]) return 0;
  Bool is_mov=!StrCmp(first_opc->str,"MOV");
  Bool is_lea=!StrCmp(first_opc->str,"LEA");
  if(!is_mov&&!is_lea) return 0;
  I64 form=-1,width=0,mem_idx=-1,reg_idx=-1,w=0;
  U64 arg=0;
  if(is_lea) {
    if(modes[0]->type!=X86MT_REG||!modes[1]->is_rip_sym) return 0;
    form=AIR_X64_ASM_RIP_LEA;
    reg_idx=0;
    mem_idx=1;
  } else if(modes[0]->type==X86MT_REG&&modes[1]->is_rip_sym) {
    form=AIR_X64_ASM_RIP_LOAD;
    reg_idx=0;
    mem_idx=1;
  } else if(modes[0]->is_rip_sym&&modes[1]->type==X86MT_REG) {
    form=AIR_X64_ASM_RIP_STORE_REG;
    mem_idx=0;
    reg_idx=1;
  } else if(modes[0]->is_rip_sym&&modes[1]->type==X86MT_IMM) {
    form=AIR_X64_ASM_RIP_STORE_IMM;
    mem_idx=0;
  } else
    return 0;
  if(modes[mem_idx]->seg!=-1) return 0;
  if(form==AIR_X64_ASM_RIP_STORE_IMM) {
    width=modes[mem_idx]->operand_sz;
    if(width!=1&&width!=2&&width!=4&&width!=8) return 0;
    if(modes[1]->machine_code||modes[1]->local_asm_undef_hash||
       modes[1]->glbl_asm_undef_hash||modes[1]->sym_name[0]) return 0;
    arg=modes[1]->imm;
  } else {
    if(modes[reg_idx]->is_upper_reg) return 0;
    switch(modes[reg_idx]->reg_type) {
      case REGT_R8: w=1; break;
      case REGT_R16: w=2; break;
      case REGT_R32: w=4; break;
      case REGT_R64: w=8; break;
      default: return 0;
    }
    if(is_lea&&w<2) return 0;
    if(modes[mem_idx]->operand_sz!=-1&&modes[mem_idx]->operand_sz!=w) return 0;
    width=w;
    arg=modes[reg_idx]->r;
  }
  I64 fixup_sz[4],fixup_em[4],q_size,e_size;
  q_size=__HC_AsmX64RipMem(NULL,0,form,width,arg,fixup_sz);
  if(q_size<4||q_size>15||fixup_sz[2]!=AIR_X64_ASM_REL32||
     fixup_sz[1]!=4||fixup_sz[0]<0||fixup_sz[0]>q_size-4||
     fixup_sz[3]!=-(q_size-fixup_sz[0])) return 0;
  e_size=__HC_AsmX64RipMem(to,15,form,width,arg,fixup_em);
  if(e_size!=q_size||fixup_em[0]!=fixup_sz[0]||fixup_em[1]!=fixup_sz[1]||
     fixup_em[2]!=fixup_sz[2]||fixup_em[3]!=fixup_sz[3]) return 0;
  if(asm_patches) {
    CAsmPatch *rel_patch=CAlloc(sizeof CAsmPatch);
    rel_patch->imm=MAlloc(sizeof CX86AddrMode);
    rel_patch->rip=rip+fixup_em[0];
    rel_patch->sz=fixup_em[1];
    rel_patch->is_rel=TRUE;
    rel_patch->is_rip_sym=TRUE;
    rel_patch->rel_bias=fixup_em[3]+fixup_em[1];
    MemCpy(rel_patch->imm,modes[mem_idx],sizeof CX86AddrMode);
    QueIns(rel_patch,asm_patches);
    MemSet(modes[mem_idx],0,sizeof(CX86AddrMode));
  }
  return e_size;
}
#endif
#ifdef AIWN_HAVE_HOLYC_X64_ROWS
I64 AsmTryAirBaseMem64(CX86Opcode *opc,CX86AddrMode **modes,U8 *out,I64 seg_size) {
  if(x64_native_rr_disabled || seg_size!=64 || opc->arity!=2) return 0;
  Bool store=modes[0]->type==X86MT_INDIR;
  CX86AddrMode *m=modes[!store],*r=modes[store];
  if(r->type!=X86MT_REG || r->reg_type!=REGT_R64 || !(0<=r->r<16) ||
     m->type!=X86MT_INDIR || m->reg_type!=REGT_R64 || m->short_addr ||
     m->seg!=-1 || !(0<=m->base<16) || (m->operand_sz!=-1 && m->operand_sz!=8) ||
     m->is_rip_sym || m->machine_code || m->label || m->local_asm_undef_hash ||
     m->glbl_asm_undef_hash || m->sym_name[0] || !(I32_MIN<=m->off<=I32_MAX)) return 0;
  I64 scale=m->scale;
  if(scale==-1) scale=0;
  if(m->idx==-1) {
    // Bare R12 keeps the noncanonical legacy path. Bare RSP is valid.
    if(m->base==12 || scale) return 0;
  } else if(!(0<=m->idx<16) || m->idx==REG_RSP || m->index_reg_type!=REGT_R64 ||
            (scale && scale!=1 && scale!=2 && scale!=4 && scale!=8)) return 0;
  // The six-word bridge carries an actual base, optional index and scale.
  // A no-base form is not normalized into a guessed base or displacement.
  I64 address=m->base|(m->idx+1)<<4|scale<<9;
  return __HC_X64BaseMem64(out,15,opc->str,r->r|store<<4,address,m->off);
}
I64 AsmTryAirNativeRR(CX86Opcode *opc,CX86AddrMode **modes,U8 *out,I64 seg_size) {
  if(x64_native_rr_disabled || seg_size!=64 || opc->arity!=2 ||
     modes[0]->type!=X86MT_REG || modes[1]->type!=X86MT_REG ||
     modes[0]->reg_type!=modes[1]->reg_type) return 0;
  I64 width;
  switch(modes[0]->reg_type) {
    case REGT_R8: width=1; break;
    case REGT_R16: width=2; break;
    case REGT_R32: width=4; break;
    case REGT_R64: width=8; break;
    default: return 0;
  }
  // Bit 4 in the normalized word distinguishes AH..BH from REX low bytes.
  // Non-register forms never call the host and keep their original patches.
  if(!(0<=modes[0]->r<16 && 0<=modes[1]->r<16)) return 0;
  return __HC_X64NativeRR(out,15,opc->str,width,modes[0]->r|modes[0]->is_upper_reg<<4,
                        modes[1]->r|modes[1]->is_upper_reg<<4);
}
I64 AsmTryAirNativeRI(CX86Opcode *opc,CX86AddrMode **modes,U8 *out,I64 seg_size) {
  if(x64_native_rr_disabled || seg_size!=64 || opc->arity!=2 ||
     modes[0]->type!=X86MT_REG || !(1<=modes[0]->r<16) || modes[1]->type!=X86MT_IMM) return 0;
  I64 width;
  switch(modes[0]->reg_type) {
    case REGT_R32: width=4; break;
    case REGT_R64: width=8; break;
    default: return 0;
  }
  CX86AddrMode *imm=modes[1];
  if(imm->machine_code || imm->label || imm->local_asm_undef_hash ||
     imm->glbl_asm_undef_hash || imm->sym_name[0] || !(I32_MIN<=imm->imm<=I32_MAX)) return 0;
  // No accumulator alternative, symbol, memory, or guest expression is
  // handed to the native group selector; those continue through legacy.
  return __HC_X64NativeRI(out,15,opc->str,width,modes[0]->r,imm->imm);
}
I64 AsmTryAirExtendedMov32(CX86Opcode *opc,CX86AddrMode **modes,U8 *out,I64 seg_size) {
  if(x64_native_rr_disabled || seg_size!=64 || opc->arity!=2 ||
     StrCmp(opc->str,"MOV") || modes[0]->type!=X86MT_REG ||
     modes[0]->reg_type!=REGT_R32 || !(8<=modes[0]->r<16) ||
     modes[1]->type!=X86MT_IMM) return 0;
  CX86AddrMode *imm=modes[1];
  if(imm->machine_code || imm->label || imm->local_asm_undef_hash ||
     imm->glbl_asm_undef_hash || imm->sym_name[0] || !(I32_MIN<=imm->imm<=I32_MAX)) return 0;
  // The legacy shorter B8+rd row attached REX.W but reserved only imm32,
  // causing the CPU to consume the following instruction as the high half.
  // Keep the six-byte layout, using the shared width-32 immediate form.
  if(AirX64EncodeRI(out,6,AIR_X64_ENC_MOV,4,modes[0]->r,imm->imm)!=6) return -1;
  return 6;
}
#endif
I64 X86EncodeOpcode(I64 rip,CX86Opcode *opc,CX86AddrMode **modes,U8 *to,CQue *asm_patches,I64 seg_size) {
  U8 dummy[STR_LEN];
  I64 segment_override=-1;
  I64 i,ext=-1,a;
  I64 operand_sz=-1,len=0,sz,indir_mode_idx=-1;
  I64 vex_vvvv=0xf,vex_l=0; //unused source reg / vector length for VEX rows
  I64 mask=1<<opc->arity-1;
  Bool is_x_sz=FALSE,wants_modrm_sib=FALSE;
  I64 rex=0,rel_sz=0; //Upper 4 bits will be 0x4 if needed
  if(!to) to=dummy;
  CX86AddrMode *indir_mode=NULL;
  CX86AddrMode *reg_mode=NULL;
  CX86AddrMode *vvvv_mode=NULL;
  CAsmPatch *patch;
  for(a=0;a!=4;a++)
    switch(opc->operands[a].u8[0]) {
      case X86_OPERAND_REL8:
        rel_sz=1;
        break;
      case X86_OPERAND_REL32:
        rel_sz=4;
        break;
    }
//Check for MOFFx/8
  for(i=0;opc->operands[i].u8[0];i++) {
    switch(opc->operands[i].u8[0]) {
      case X86_OPERAND_MOFF8:
      case X86_OPERAND_MOFFx:
        for(a=0;a!=opc->arity;a++)
	  if(modes[a]->type==X86MT_INDIR)
	    indir_mode=modes[a];
    }
  }
//Check for segment overides
  for(a=0;a!=opc->arity;a++)
    if(modes[a]->type==X86MT_INDIR)
      if(-1!=modes[a]->seg) {
        switch(modes[a]->r) {
	  case 0: //ES
	    segment_override=0x26;
	    break;
	  case 1: //CS
	    segment_override=0x3e;
	    break;
	  case 2: //SS
	    segment_override=0x36;
	    break;
	  case 3: //DS
	    segment_override=0x3e;
	    break;
	  case 4: //FS
	    segment_override=0x64;
	    break;
	  case 6: //FS
	    segment_override=0x65;
	    break;
	  default:
	    throw('Asm');
        }
      }
//Chect RMx/Rx/IMMx to see if we need to supply 0x66/REX.w/nothing
  for(i=0;i!=4;i++)
    switch(opc->operands[i].u8[0]) {
      start:
        case X86_OPERAND_MOFFx:
        case X86_OPERAND_Mx:
        case X86_OPERAND_RMx:
//Try memory size
	  for(a=0;a!=opc->arity;a++)
	    if(modes[a]->type==X86MT_INDIR)
	      operand_sz=modes[a]->operand_sz;
        case X86_OPERAND_CONST_Rx:
        case X86_OPERAND_Rx:
//Then guess from register size
	  for(a=0;a!=opc->arity;a++)
	    if(modes[a]->type==X86MT_REG&&operand_sz==-1) {
	      switch(modes[a]->reg_type) {
	        case REGT_R8: operand_sz=1; break;
	        case REGT_R16: operand_sz=2; break;
	        case REGT_R32: operand_sz=4; break;
	        case REGT_R64: operand_sz=8; break;
	      }
	    }
	  break;
        case X86_OPERAND_IMMx:
//If nothing matched,check immediate size
	  for(a=0;a!=opc->arity;a++)
	    if(modes[a]->type==X86MT_IMM&&operand_sz==-1)
	      if(opc->operands[i].u8[0]==X86_OPERAND_IMMx) {
	        if(I16_MIN<=modes[a]->imm<=I16_MAX&&!modes[a]->machine_code)
		  operand_sz=2;
	        else
		  operand_sz=4;
	        break;
	      }
      end:
        is_x_sz=TRUE;
    }
  //Default operand size for size-less operands follows the segment size set
  //by USE16/USE32/USE64.  Explicit-size registers (AX/EAX/RAX) set operand_sz
  //above and are unaffected.
  if(operand_sz==-1&&opc->operands[0].u8[0]) {
    if(seg_size==16)
      operand_sz=2;
    else if(seg_size==32)
      operand_sz=4;
    else
      operand_sz=8;
  }

  if(X86_OPCF_MODRM&opc->flags) {
    for(a=0,i=0;i!=4;i++)
      if(opc->operands[i].u8[0]==X86_OPERAND_EXT)
        ext=opc->operands[i].u8[1];
    for(a=0,i=0;i!=4&&a<opc->arity;i++) {
      if(opc->operands[i].u8[0]) {
        switch(opc->operands[i].u8[0]) {
	  case 0: goto mdrm_fin;
	  case X86_OPERAND_M8:
	  case X86_OPERAND_M16:
	  case X86_OPERAND_M32:
	  case X86_OPERAND_M64:
	  case X86_OPERAND_M80:
	  case X86_OPERAND_Mx:
	  case X86_OPERAND_RMMM64:
	  case X86_OPERAND_MOFFx:
	  case X86_OPERAND_MOFF8:
	    if(!indir_mode) {
	      indir_mode_idx=a;
	      indir_mode=modes[a];
	      a++;
	    }
	    break;
	  case X86_OPERAND_FRM32:
	  case X86_OPERAND_FRM64:
	  case X86_OPERAND_RM8:
	  case X86_OPERAND_RM16:
	  case X86_OPERAND_RM32:
	  case X86_OPERAND_RM64:
	  case X86_OPERAND_RMx:
	  case X86_OPERAND_RMXMM:
	  case X86_OPERAND_RMXMM128:
	  case X86_OPERAND_RMXMM64:
	  case X86_OPERAND_RMXMM32:
	  case X86_OPERAND_RMMM:
	    if(!indir_mode) {
	      indir_mode_idx=a;
	      indir_mode=modes[a];
	      a++;
	      break;
	    }
	  case X86_OPERAND_R8:
	  case X86_OPERAND_R16:
	  case X86_OPERAND_R32:
	  case X86_OPERAND_R64:
	  case X86_OPERAND_Rx:
	  case X86_OPERAND_RXMM:
	  case X86_OPERAND_RMM:
	  case X86_OPERAND_FR:
	  case X86_OPERAND_SREG:
	  case X86_OPERAND_STi:
	    if(!reg_mode&&ext==-1) {
	      reg_mode=modes[a];
	      a++;
	    } else if(!indir_mode) {
	      indir_mode_idx=a;
	      indir_mode=modes[a];
	      a++;
	    }
	    break;
	  case X86_OPERAND_VVVV:
	    if(!vvvv_mode) {
	      vvvv_mode=modes[a];
	      a++;
	    }
	    break;
	  case X86_OPERAND_ST0:
//This is implicit
	    a++;
        }
      }
    }
mdrm_fin:
    wants_modrm_sib=TRUE;
  } else if(opc->flags&X86_OPCF_ADD_REG) {
    for(a=0;a!=opc->arity&&!reg_mode;a++)
      for(i=0;i!=4;i++)
        if(opc->operands[i].u8[0]&&ModeMatch(opc->operands[i],modes[a],operand_sz)&&Bt(&mask,a))
	  switch(opc->operands[i].u8[0]) {
	    case X86_OPERAND_R8:
	    case X86_OPERAND_R16:
	    case X86_OPERAND_R32:
	    case X86_OPERAND_R64:
	    case X86_OPERAND_Rx:
	    case X86_OPERAND_RXMM:
	    case X86_OPERAND_RMM:
	    case X86_OPERAND_ST0:
	    case X86_OPERAND_STi:
	    case X86_OPERAND_FR:
	    case X86_OPERAND_SREG:
	      if(!reg_mode) {
	        Btr(&mask,a);
	        reg_mode=modes[a];
	      }
	  }
  }
  if(operand_sz==8)
    rex|=0x48;
  if(opc->flags&X86_OPCF_REXW)
    rex|=0x48;
  if(X86_OPCF_REX&opc->flags)
    rex|=0x40;
  if(opc->flags&X86_OPCF_ADD_REG) {
    if(reg_mode&&reg_mode->r&0b1000) 
      rex|=0x41;
  } else if(reg_mode&&reg_mode->r&0b1000)
    rex|=0x40|0b100;
  if(indir_mode&&indir_mode->type==X86MT_INDIR) {
    rex|=0x40;
    if(indir_mode->base!=-1&&indir_mode->base&0b1000)
      rex|=1;
    if(indir_mode->idx!=-1&&indir_mode->idx&0b1000)
      rex|=0b10;
  }
  if(indir_mode&&indir_mode->type==X86MT_REG) {
    if(indir_mode->base!=-1&&indir_mode->base&0b1000)
      rex|=0x41;
  }
/*
//SPL,BPL,SIL,DIL require REX
if(reg_mode&&reg_mode->type==X86MT_REG)
switch(reg_mode->r) {
case REG_RSP:
case REG_RBP:
case REG_RSI:
case REG_RDI:
if(reg_mode->reg_type==REGT_R8)
rex|=0x40;
}
//SPL,BPL,SIL,DIL require REX
if(indir_mode&&indir_mode->type==X86MT_REG)
switch(indir_mode->r) {
case REG_RSP:
case REG_RBP:
case REG_RSI:
case REG_RDI:
if(indir_mode->reg_type==REGT_R8)
rex|=0x40;
}
*/

  //Prefix group 2
  if(segment_override!=-1)
    to[len++]=segment_override;

  if(opc->vex!=-1) {
//VEX rows encode the mandatory prefix in pp and REX.R/X/B inverted in
//the payload.  vvvv=0xf means the unused (destructive) source register.
    if(vvvv_mode) vex_vvvv=vvvv_mode->r&0xf;
    I64 pp=opc->vex_pp;
    I64 w=(rex>>3)&1;
    if(opc->vex_w!=-1) w=opc->vex_w;
    I64 rxb=(~rex)&0x7;
    if(opc->vex==1&&!(rex&0b11)&&w==0) {
      to[len++]=0xc5;
      to[len++]=(rxb&4)<<5|(vex_vvvv<<3)|(vex_l<<2)|pp;
    } else {
      to[len++]=0xc4;
      // VEX3 byte1 = W | R'/X'/B' (bits 6:4) | mmmmm (bits 3:0).
      to[len++]=(w<<7)|((rxb&0x7)<<4)|opc->vex;
      to[len++]=(vex_vvvv<<3)|(vex_l<<2)|pp;
    }
  } else {
    //Curated mode flags: under USE16 a natural-16 opcode's mandatory 0x66
    //prefix is redundant (skip it); a natural-32 opcode needs 0x66 added.
    if(opc->pf==0x66&&opc->mode==X86_MODF_OP16&&seg_size==16) {
      //operand size is already the 16-bit default -- no prefix needed
    } else if(opc->pf!=-1)
      to[len++]=opc->pf;
    if(seg_size==16&&opc->mode==X86_MODF_OP32&&opc->pf!=0x66)
      to[len++]=0x66;
//Prefix group 3(Operand size prefix)
    if(is_x_sz&&operand_sz==2) {
      to[len++]=0x66;
    }
//Prefix group 4(Address size override).  USE16/USE32 select 32-bit addressing
//in long mode (0x67).  Skip it for RIP-relative labels and patched frame
//locals: those fixups assume 64-bit RBP/RIP addressing and would break.
    if(seg_size==32&&indir_mode&&indir_mode->base!=REG_RIP&&
       !indir_mode->machine_code&&!indir_mode->local_asm_undef_hash&&
       !indir_mode->glbl_asm_undef_hash) {
      to[len++]=0x67;
    }
//REX must be the last legacy prefix before the opcode.
    if(rex&0x40) {
      to[len++]=rex;
    }
    if(opc->_0f!=-1) {
      to[len++]=0x0f;
    }
  }
  if(opc->flags&X86_OPCF_ADD_REG) {
    to[len++]=opc->po+(reg_mode->r&0b111);
  } else {
    to[len++]=opc->po;
  }
  if(opc->vex==-1&&opc->so!=-1) {
    to[len++]=opc->so;
  }
  if(wants_modrm_sib) {
    if(reg_mode)
      ext=reg_mode->r&0b111;
    if(indir_mode->type==X86MT_INDIR) {
//no base reg in 64-bit mode means rip relative disp32 sib base=101,mod=00
//final rip isnt known til JITFixupAiwniosAOTBlob so always patch it up
//even for imms already resolved and mark it relative (32bit absolute
//disp32 would want is_rel=FALSE but were in 64bit land
      if(indir_mode->machine_code||indir_mode->base==-1) {
        if(!asm_patches)
	  len+=EncodeSib(to+len,ext,indir_mode->scale,indir_mode->idx,indir_mode->base,
	        I32_MAX);
        else {
	  patch=CAlloc(sizeof CAsmPatch);
	  patch->imm=MAlloc(sizeof CX86AddrMode);
	  MemCpy(patch->imm,modes[indir_mode_idx],sizeof CX86AddrMode);
	  if(indir_mode->base==-1)
	    patch->is_rel=TRUE;
	  QueIns(patch,asm_patches);
	  len+=EncodeSib(to+len,ext,indir_mode->scale,indir_mode->idx,indir_mode->base,
	        I32_MAX,&patch->sz);
	  patch->rip=rip+len-patch->sz;
	  MemSet(modes[indir_mode_idx],0,sizeof(CX86AddrMode));  //"Steal" the machine code by NULLing
        }
      } else if(seg_size==16) {
        //16-bit address form (no SIB, disp16) for cross-assembly output.
        len+=EncodeSib16(to+len,ext,indir_mode->scale,indir_mode->idx,
	      indir_mode->base,indir_mode->off);
      } else {
        // The shared field packer returns the byte count in both passes.
        I64 shared_size=0;
#ifndef AIWN_EXPERIMENTAL_ASSEMBLAIR
        // Default fixed-memory route excludes symbolic and indirect control operands.
        if(!indir_mode->local_asm_undef_hash&&!indir_mode->glbl_asm_undef_hash&&
           !(opc->po==0xFF&&2<=ext<=5))
#endif
          shared_size=__HC_AsmAddr32(to+len,ext,indir_mode->scale,indir_mode->idx,
                                     indir_mode->base,indir_mode->off);
        if(shared_size) len+=shared_size;
        else len+=EncodeSib(to+len,ext,indir_mode->scale,indir_mode->idx,
                           indir_mode->base,indir_mode->off);
      }
    } else if(indir_mode->type==X86MT_REG)
      to[len++]=0b11000000|ext<<3|(indir_mode->r&0b111);
  }
  if(!rel_sz) {
    for(a=0;a<opc->arity;)
      for(i=0;i!=4;i++)
        if(opc->operands[i].u8[0]) {
	  if(opc->operands[i].u8[0]!=X86_OPERAND_EXT) {
	    if(modes[a]->machine_code) {
	      switch(opc->operands[i].u8[0]) {
	        start:
		  case X86_OPERAND_IMMx:
		    if(operand_sz==2)
		      sz=2;
		    else
		      sz=4;
		    break;
		  case X86_OPERAND_IMM8:
		    sz=1;
		    break;
		  case X86_OPERAND_IMM16:
		    sz=2;
		    break;
		  case X86_OPERAND_IMM32:
		    sz=4;
		    break;
		  case X86_OPERAND_IMM64:
		    sz=8;
		    break;
	        end:
		  if(asm_patches) {
		    patch=CAlloc(sizeof CAsmPatch);
		    patch->imm=MAlloc(sizeof CX86AddrMode);
		    patch->rip=rip+len;
		    patch->sz=sz;
		    MemCpy(patch->imm,modes[a],sizeof CX86AddrMode);
		    QueIns(patch,asm_patches);
		    MemSet(modes[a],0,sizeof CX86AddrMode); //"Steal" the machine code by nulling
		  }
		  len+=sz;
	      }
	    } else {
	      switch(opc->operands[i].u8[0]) {
	        case X86_OPERAND_IMMx:
		  if(operand_sz==2) {
		    to[len](I16)=modes[a]->imm;
		    len+=2;
		  } else {
		    to[len](I32)=modes[a]->imm;
		    len+=4;
		  }
		  break;
	        case X86_OPERAND_IMM8:
		  to[len++]=modes[a]->imm;
		  break;
	        case X86_OPERAND_IMM16:
		  to[len](I16)=modes[a]->imm;
		  len+=2;
		  break;
	        case X86_OPERAND_IMM32:
		  to[len](I32)=modes[a]->imm;
		  len+=4;
		  break;
	        case X86_OPERAND_IMM64:
		  to[len](I64)=modes[a]->imm;
		  len+=8;
	      }
	    }
	    if(opc->operands[i].u8[0]!=X86_OPERAND_EXT)
	      a++;
	  }
        } else
	  break;
  }
  if(rel_sz) {
    for(a=0;a!=opc->arity;a++)
      if(modes[a]->type==X86MT_IMM) {
        if(asm_patches) {
	  patch=CAlloc(sizeof CAsmPatch);
	  patch->imm=MAlloc(sizeof CX86AddrMode);
	  patch->rip=rip+len;
	  patch->is_rel=TRUE;
	  patch->sz=rel_sz;
	  MemCpy(patch->imm,modes[a],sizeof CX86AddrMode);
	  QueIns(patch,asm_patches);
	  MemSet(modes[a],0,sizeof CX86AddrMode); //"Steal" the machine code by nulling
	  len+=rel_sz;
        } else {
	  len+=rel_sz;
        }
        break;
      }
  }
  for(a=0;opc->operands[a].u8[0];a++) {
    switch(opc->operands[a].u8[0]) {
      case X86_OPERAND_MOFFx:
      case X86_OPERAND_MOFF8:
        if(asm_patches&&indir_mode->machine_code) {
	  patch=CAlloc(sizeof CAsmPatch);
	  patch->imm=MAlloc(sizeof CX86AddrMode);
	  patch->sz=8;
	  MemCpy(patch->imm,indir_mode,sizeof CX86AddrMode);
	  QueIns(patch,asm_patches);
	  MemSet(indir_mode,0,sizeof(CX86AddrMode));  //"Steal" the machine code by NULLing
	  len+=8;
        } else {
	  to[len](I64)=indir_mode->off;
	  len+=8;
        }
    }
  }
fin:
  return len;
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
class CToFill:CQue {
  CHashExport *h;
};
U0 AsmResolvePatches(CCmpCtrl *cc,CQue *patches) {
  CAsmPatch *patch;
  I64 b,i;
  CAsmUndefHash *tab,*cur;
  CHashImport *h;
  CMemberLst *mlst;
  CHashExport *exp;
  CCodeMisc *cm;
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
    if(patch->imm->machine_code) {
      if(!(cc->flags&CCF_AOT_COMPILE))
        patch->imm->off=(*patch->imm->machine_code)();
      Free(patch->imm->machine_code);
      patch->imm->machine_code=NULL;
    }
    LinkedLstDel(tab);
nxt:
    patch=patch->next;
  }
}
//Serialize the assembler's patch/label lists into the flat 80-byte POD records
//expected by the C IR and Rust backend.  We write the bytes directly instead
//of declaring a new HolyC class: adding a class to KernelA.HH corrupts
//bootstrapped HCRT2.  This is the single point where symbolic operands are
//resolved: AsmResolvePatches() runs the expression thunks, which return the
//final symbol value for globals/frame-locals and the still blob-relative
//offset for labels defined in this blob.
U8 *AsmSerializeRelocs(CCmpCtrl *cc,CQue *asm_patches,CQue *to_fill,I64 *_n)
{
  CAsmPatch *patch;
  CToFill *tmp_tf;
  CAsmUndefHash *tab,*cur;
  CHash *h;
  U8 *out,*r;
  U8 *is_local,*is_frame,*names;
  I64 *frame_off,*local_off;
  I64 n=0,idx=0,i,j;
  U8 *src;

  patch=asm_patches->next;
  while(patch!=asm_patches) {
    if(patch->imm) n++;
    patch=patch->next;
  }
  tmp_tf=to_fill->next;
  while(tmp_tf!=to_fill) { n++; tmp_tf=tmp_tf->next; }
  if(!n) { *_n=0; return NULL; }

  out=CAlloc(n*AIWN_ASM_RELOC_SZ);
  is_local=CAlloc(n*sizeof U8);
  is_frame=CAlloc(n*sizeof U8);
  frame_off=CAlloc(n*sizeof I64);
  local_off=CAlloc(n*sizeof I64);
  names=CAlloc(n*AIWN_ASM_RELOC_NAME_MAX);

  //Capture names and classify references BEFORE AsmResolvePatches() deletes
  //the undefined-hash chains.
  idx=0;
  patch=asm_patches->next;
  while(patch!=asm_patches) {
    if(patch->imm) {
      tab=patch->imm->local_asm_undef_hash;
      if(!tab) tab=patch->imm->glbl_asm_undef_hash;
      cur=tab;
      if(cur) {
        src=cur->hash->str;
        for(j=0;j<AIWN_ASM_RELOC_NAME_MAX-1&&src[j];j++)
          names[idx*AIWN_ASM_RELOC_NAME_MAX+j]=src[j];
        names[idx*AIWN_ASM_RELOC_NAME_MAX+j]=0;
      } else if(patch->imm->sym_name[0]) {
        src=patch->imm->sym_name;
        for(j=0;j<AIWN_ASM_RELOC_NAME_MAX-1&&src[j];j++)
          names[idx*AIWN_ASM_RELOC_NAME_MAX+j]=src[j];
        names[idx*AIWN_ASM_RELOC_NAME_MAX+j]=0;
      }
      if(cur) {
        h=HashFind(src,Fs->hash_table,HTT_EXPORT_SYS_SYM,1);
        tmp_tf=to_fill->next;
        while(tmp_tf!=to_fill) {
          if(h==tmp_tf->h||!StrCmp(src,tmp_tf->h->str)) {
            is_local[idx]=TRUE;
            //Blob-relative label offset; thunks are not evaluated in AOT so
            //take it from the label definition directly (as EXPORT records do).
            local_off[idx]=tmp_tf->h->val;
            break;
          }
          tmp_tf=tmp_tf->next;
        }
        if(!is_local[idx]&&cc->htc.fun) {
          i=StrLen(cc->htc.fun->str);
          if(!StrNCmp(src,cc->htc.fun->str,i)&&
                src[i]=='.'&&MemberFind(src+i+1,cc->htc.fun)) {
            is_frame[idx]=TRUE;
            //Stack grows down: the local lives at frame_base - (-offset).
            //Record the resolved frame offset directly, since in AOT the
            //expression thunk resolves &v[RBP] to an unrelated absolute addr.
            frame_off[idx]=-MemberFind(src+i+1,cc->htc.fun)->offset;
          }
        }
      }
      idx++;
    }
    patch=patch->next;
  }

  AsmResolvePatches(cc,asm_patches);

  idx=0;
  patch=asm_patches->next;
  while(patch!=asm_patches) {
    if(patch->imm) {
      r=out+idx*AIWN_ASM_RELOC_SZ;
      r(U32*)[0]=patch->rip;
      r[4]=patch->sz;
      if(is_local[idx]) {
        r[5]=ASM_RELOC_LOCAL;
        if(patch->is_rel) r[6]|=ASM_RELOC_F_REL;
      } else if(is_frame[idx])
        r[5]=ASM_RELOC_FRAME;
      else if(patch->is_rel)
        r[5]=ASM_RELOC_REL;
      else
        r[5]=ASM_RELOC_ABS;
      if(is_frame[idx])
        (r+8)(I64*)[0]=frame_off[idx];
      else if(is_local[idx])
        (r+8)(I64*)[0]=local_off[idx];
      else
        (r+8)(I64*)[0]=patch->imm->off;
      for(j=0;j<AIWN_ASM_RELOC_NAME_MAX;j++)
        r[16+j]=names[idx*AIWN_ASM_RELOC_NAME_MAX+j];
      idx++;
    }
    patch=patch->next;
  }

  //Label definitions: addend is blob-relative; Rust publishes blob_base+addend.
  tmp_tf=to_fill->next;
  while(tmp_tf!=to_fill) {
    r=out+idx*AIWN_ASM_RELOC_SZ;
    r[5]=ASM_RELOC_EXPORT;
    if(tmp_tf->h->type&HTF_EXPORT) r[6]|=ASM_RELOC_F_EXPORT;
    (r+8)(I64*)[0]=tmp_tf->h->val;
    src=tmp_tf->h->str;
    for(j=0;j<AIWN_ASM_RELOC_NAME_MAX-1&&src[j];j++)
      r[16+j]=src[j];
    tmp_tf=tmp_tf->next;
    idx++;
  }
  Free(is_local);
  Free(is_frame);
  Free(frame_off);
  Free(local_off);
  Free(names);
  *_n=idx;
  return out;
}

U0 JITFixupAiwniosAOTBlob(CCmpCtrl *cc,CAiwniosAOTBlob *blob,U8 *buf) {
  CToFill *to_fill=blob->to_fill,*tmp_to_fill;
  CAsmPatch *patch,*next_patch;
  I64 tmp,sz;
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
    if(patch->imm) {
      if(patch->is_rip_sym) {
        CToFill *rip_tf=to_fill->next;
        Bool rip_found=FALSE;
        I64 rip_target=0;
        while(rip_tf!=to_fill) {
          if(!StrCmp(patch->imm->rip_sym,rip_tf->h->str)) {
            rip_target=rip_tf->h->val;
            rip_found=TRUE;
            break;
          }
          rip_tf=rip_tf->next;
        }
        if(!rip_found) {
          tmp_to_fill=to_fill->next;
          while(tmp_to_fill!=to_fill) {
            if(!(tmp_to_fill->h->type&HTF_EXPORT))
              HashRemDel(tmp_to_fill->h,Fs->hash_table);
            tmp_to_fill=tmp_to_fill->next;
          }
          LexExcept(cc,"Undefined RIP-relative label at ");
        }
        tmp=(rip_target-(buf+patch->sz+patch->rip))+patch->rel_bias+patch->imm->off;
        if(tmp<-2147483648||tmp>2147483647) {
          tmp_to_fill=to_fill->next;
          while(tmp_to_fill!=to_fill) {
            if(!(tmp_to_fill->h->type&HTF_EXPORT))
              HashRemDel(tmp_to_fill->h,Fs->hash_table);
            tmp_to_fill=tmp_to_fill->next;
          }
          LexExcept(cc,"Asm RIP-relative disp out of range at ");
        }
        buf[patch->rip](U32)=tmp;
        Free(patch->imm);
        patch->imm=NULL;
      } else {
        tmp=patch->imm->off;
        switch(sz=patch->sz) {
          case 1:
	    if(patch->is_rel) {
	      tmp-=buf+sz+patch->rip;
	      if(tmp<-128||tmp>127)
	        LexExcept(cc,"Asm rel8 out of range at ");
	    }
	    buf[patch->rip]=tmp;
	    break;
          case 2:
	    if(patch->is_rel) {
	      tmp-=buf+sz+patch->rip;
	      if(tmp<-32768||tmp>32767)
	        LexExcept(cc,"Asm rel16 out of range at ");
	    }
	    buf[patch->rip](U16)=tmp;
	    break;
          case 4:
	    if(patch->is_rel) {
	      tmp-=buf+sz+patch->rip;
//use absolute imm64 instead, jit cant reach outside of +-2gb ie the data heap
	      if(tmp<-2147483648||tmp>2147483647)
	        LexExcept(cc,"Asm RIP-relative disp out of range, use MOV reg64,sym at ");
	    }
	    buf[patch->rip](U32)=tmp;
	    break;
          case 8:
	    if(patch->is_rel)
	      buf[patch->rip](U64)=tmp-(buf+sz+patch->rip);
	    else
	      buf[patch->rip](U64)=tmp;
	    break;
        }
        Free(patch->imm);
        patch->imm=NULL;
      }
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
#ifdef AIWN_HAVE_HOLYC_X64_ROWS
I64 AsmTryVexRRR(U8 *name,CX86AddrMode **modes,U8 *out) {
  I64 i,w,width=0,regs=0;
  CX86AddrMode *m;
  for(i=0;i<3;i++) {
    m=modes[i];
    if(!(0<=m->r<16)) return 0;
    if(m->type==X86MT_YMM) w=32;
    else if(m->type==X86MT_REG&&m->reg_type==REGT_XMM) w=16;
    else return 0;
    if(i&&w!=width) return 0;
    width=w;
    regs|=m->r<<(4*i);
  }
  return __HC_X64VexRRR(out,15,name,width,regs);
}
#ifdef AIWN_EXPERIMENTAL_ASSEMBLAIR
// Transfer only operands the guest resolved without labels, relocations or
// code fragments. The host chooses their roles and final size from its table.
I64 AsmTryVexOperands(U8 *name,CX86AddrMode **modes,I64 count,U8 *out) {
  I64 n,argv[24],*arg;
  CX86AddrMode *m;
  for(n=0;n<count;n++) {
    m=modes[n];
    if(m->machine_code || m->label || m->glbl_asm_undef_hash ||
       m->local_asm_undef_hash || m->sym_name[0] || m->is_rip_sym || m->seg!=-1)
      return 0;
    arg=&argv[n*6];
    MemSetU64(arg,0,6);
    if(m->type==X86MT_YMM ||
       (m->type==X86MT_REG && m->reg_type==REGT_XMM)) {
      arg[0]=X86MT_YMM; arg[2]=m->r;
      if(m->type==X86MT_YMM) arg[1]=32;
      else arg[1]=16;
    } else if(m->type==X86MT_INDIR) {
      // The typed VEX memory operand currently carries no explicit size.
      if(m->short_addr!=0 || m->base<0 || m->reg_type!=REGT_R64 ||
         (m->idx>=0 && m->index_reg_type!=REGT_R64) || m->operand_sz!=-1)
        return 0;
      arg[0]=X86MT_INDIR; arg[2]=m->base; arg[3]=m->idx;
      if(m->scale<0) arg[4]=1;
      else arg[4]=m->scale;
      arg[5]=m->off;
    } else if(m->type==X86MT_IMM) {
      arg[0]=X86MT_IMM; arg[5]=m->imm;
    } else return 0;
  }
  return __HC_AsmVexOperands(name,count,argv,out);
}
#endif
#endif
#ifdef AIWN_EXPERIMENTAL_ASSEMBLAIR
// Adapt already parsed operands. Never evaluate an operand a second time or
// expose a guest hash/patch pointer to the host. A zero result selects the
// existing encoder, including its selected row, patches and diagnostics.
I64 AsmTryNative(CX86Opcode *opc,CX86AddrMode **modes,I64 size,U8 *out,I64 seg_size,I64 *row) {
  I64 n,w,argv[12],*arg;
  CX86AddrMode *m;
  if(seg_size!=64 || size<=0 || size>15 || opc->arity>2) return 0;
  for(n=0;n<opc->arity;n++) {
    m=modes[n]; arg=&argv[n*6];
    if(m->machine_code || m->label || m->glbl_asm_undef_hash ||
       m->local_asm_undef_hash || m->sym_name[0] || m->is_rip_sym || m->seg!=-1) return 0;
    MemSetU64(arg,0,6);
    arg[0]=m->type;
    switch(m->type) {
      case X86MT_REG:
        switch(m->reg_type) {
          case REGT_R8: w=1; break;
          case REGT_R16: w=2; break;
          case REGT_R32: w=4; break;
          case REGT_R64: w=8; break;
          default: return 0;
        }
        // The guest mode loses the distinction between AH and SPL, etc.
        if(w==1 && 4<=m->r<=7) return 0;
        arg[1]=w; arg[2]=m->r;
        break;
      case X86MT_INDIR:
        // Legacy base-less operands always reserve a relocation patch.
        if(m->short_addr!=0 || m->base<0) return 0;
        arg[1]=m->operand_sz; arg[2]=m->base; arg[3]=m->idx;
        if(m->scale<0) arg[4]=1; else arg[4]=m->scale;
        arg[5]=m->off;
        break;
      case X86MT_IMM: arg[5]=m->imm; break;
      default: return 0;
    }
  }
  return __HC_AsmEncodeNative(opc->str,opc->arity,argv,size,out,row);
}
extern CAiwniosAOTBlob *PrsAsmChecked(CCmpCtrl *cc);
CAiwniosAOTBlob *PrsAsmBlkImpl(CCmpCtrl *cc,I64 flags,I64 *masks,I64 *rows) {
#else
CAiwniosAOTBlob *PrsAsmBlk(CCmpCtrl *cc,I64 flags=0) {
#endif
  Bool one_ins=FALSE;
#ifdef AIWN_EXPERIMENTAL_ASSEMBLAIR
  U8 *raw_start=NULL,*raw_end=NULL;
  CLexFile *raw_file=NULL;
  I64 contract_regs=0,contract_meta=0;
  if(masks) goto enter0; // Checked header consumed the opening brace.
#endif
  if(flags&CMPF_ONE_ASM_INS) {
    one_ins=TRUE;
    goto enter0;
  }
  if(cc->token==TK_IDENT&&cc->hash_entry&&!StrCmp(cc->hash_entry->str,"asm")) {
    I64 next_tok=Lex(cc);
#ifdef AIWN_EXPERIMENTAL_ASSEMBLAIR
    if(next_tok=='(') return PrsAsmChecked(cc);
#endif
    if(next_tok!='{')
      LexExcept(cc,"Expected a '{' at");
#ifdef AIWN_EXPERIMENTAL_ASSEMBLAIR
    // The default contract runs on the source text of the block. The lexer
    // buffer is the exact spelling; an include or macro expansion cannot be
    // represented by this span and is skipped later.
    raw_start=cc->cur_buf_ptr;
    raw_file=cc->lex_include_stk;
#endif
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
  CX86Opcode *opc,*first_opc,*best;
  CQue *asm_patches=MAlloc(sizeof CQue),*to_fill=MAlloc(sizeof CQue);
  I64 arity,arg_cnt,best_sz,sz,len=0,tmp,idx;
  Bool native_vex;
#ifdef AIWN_HAVE_HOLYC_X64_ROWS
  U8 vex_bytes[15];
  I64 vex_arities,vex_operands;
#endif
  U8 *buf=MAlloc(64),dummy[STR_LEN],*fbuf;
#ifdef AIWN_EXPERIMENTAL_ASSEMBLAIR
  U8 chosen_bytes[15];
  I64 nchecked=0,*row=NULL;
#endif
  CCodeMisc *cm;
  CHashExport *exp;
  CHashImport *imp;
  CX86AddrMode *dir_am;
  I64 dir_align,dir_end;
  U8 dir_fill,*dir_fname,*dir_pad;
  CToFill *tmp_to_fill;
  CX86AddrMode *modes[4],*tmp_mode;
  CAsmPatch *patch,*next_patch;
  I64 seg_size=64;
  Bool has_rip_sym;
  QueInit(asm_patches);
  QueInit(to_fill);
enter:
  MemSetU64(modes,NULL,4);
#ifdef AIWN_EXPERIMENTAL_ASSEMBLAIR
  if(masks && cc->token!=';') {
    // No labels, directives, relocations or fallback in checked blocks.
    if(nchecked>=32 || !cc->hash_entry || !(cc->hash_entry->type&HTT_OPCODE))
      goto checked_unsupported;
    row=rows+nchecked*14;
  }
#endif
  first_opc=NULL;
  native_vex=FALSE;
  if(cc->hash_entry&&cc->hash_entry->type&HTT_OPCODE) first_opc=cc->hash_entry;
#ifdef AIWN_HAVE_HOLYC_X64_ROWS
  vex_arities=0; vex_operands=0;
  // Keep the exact legacy arity, including the old two-operand and
  // three-operand-with-immediate guessed rows. A trailing comma can
  // select a longer generated form; custom rows retain their path.
  if(seg_size==64&&!one_ins&&!x64_native_rr_disabled&&cc->token==TK_IDENT&&
     *cc->cur_str=='V'&&
#ifdef AIWN_EXPERIMENTAL_ASSEMBLAIR
     !masks&&
#endif
     ((first_opc&&first_opc->vex>0&&(first_opc->arity==2
#ifdef AIWN_EXPERIMENTAL_ASSEMBLAIR
         ||first_opc->arity==3
#endif
       ))||
      (!first_opc&&(!cc->hash_entry||
       !(cc->hash_entry->type&(HTT_KEYWORD|HTT_ASM_KEYWORD))))))
  {
    if(__HC_X64VexRRR(NULL,0,cc->cur_str,0,0)) vex_arities=1<<3;
#ifdef AIWN_EXPERIMENTAL_ASSEMBLAIR
    vex_operands=__HC_AsmVexOperands(cc->cur_str,0,NULL,NULL);
    if(first_opc&&first_opc->arity==3) {
      vex_operands&=1<<4;
      vex_arities=0;
    }
    vex_arities|=vex_operands;
#endif
    native_vex=vex_arities!=0;
  }
#endif
  if(first_opc||native_vex) {
    if(first_opc) arity=first_opc->arity;
    else {
      StrCpy(dummy,cc->cur_str);
      arity=3;
#ifdef AIWN_HAVE_HOLYC_X64_ROWS
      if(!(vex_arities&(1<<3))) arity=4;
#endif
    }
    Lex(cc);
    // Mnemonics new to the native selector can still be defined as labels,
    // just as when the guest hash does not contain those names.
    if(!first_opc&&(cc->token==':'||cc->token==TK_DBL_COLON)) goto asm_named_label;
    for(arg_cnt=0;arg_cnt<arity;arg_cnt++) {
      if(arg_cnt) {
        if(cc->token!=',') {
	  LexExcept(cc,"Expected ',' at");
	  Free(buf);
	  throw('Asm');
        }
        Lex(cc);
      }
#ifdef AIWN_HAVE_HOLYC_X64_ROWS
      // New operands are vectors, integer literals or bracketed addresses,
      // not bare unresolved symbols. The legacy positions are unmodified.
      if(native_vex&&(!first_opc||arg_cnt>=first_opc->arity)&&
         !(cc->token==TK_IDENT&&
           ((cc->hash_entry&&cc->hash_entry->type&HTT_REG&&
             cc->hash_entry(CHashReg *)->reg_type==REGT_XMM)||AsmYmmNumber(cc)>=0))&&
         !(vex_operands&&(cc->token=='['||cc->token==TK_I64||cc->token=='-')))
        goto bad_vex_operands;
#endif
      modes[arg_cnt]=PrsX86AddrMode(cc,native_vex,first_opc&&arg_cnt<first_opc->arity);
      if(!modes[arg_cnt]) {
        while(--arg_cnt>=0)
	  Free(modes[arg_cnt]);
        LexExcept(cc,"Expected addressing mode at");
        Free(buf);
        throw('Asm');
      }
#ifdef AIWN_HAVE_HOLYC_X64_ROWS
      if(native_vex&&arity<4&&arg_cnt+1==arity&&cc->token==','&&
         (vex_arities>>(arity+1))) arity++;
#endif
    }
#ifdef AIWN_HAVE_HOLYC_X64_ROWS
    if(native_vex&&arg_cnt>=3&&(!first_opc||arg_cnt>first_opc->arity)) {
      if(cc->token!=','&&cc->token!='{'&&(vex_arities&(1<<arg_cnt))) {
        U8 *name=dummy;
        if(first_opc) name=first_opc->str;
        sz=0;
#ifdef AIWN_EXPERIMENTAL_ASSEMBLAIR
        if(vex_operands&(1<<arg_cnt)) sz=AsmTryVexOperands(name,modes,arg_cnt,vex_bytes);
#endif
        if(sz<=0&&arg_cnt==3) sz=AsmTryVexRRR(name,modes,vex_bytes);
        if(sz>0) {
          MemCpy(dummy,vex_bytes,sz);
          goto add_asm_bytes;
        }
      }
      goto bad_vex_operands;
    }
    for(idx=0;idx<arg_cnt;idx++)
      if(modes[idx]->type==X86MT_YMM) goto bad_vex_operands;
#endif
    has_rip_sym=FALSE;
    for(idx=0;idx<arg_cnt;idx++)
      if(modes[idx]->is_rip_sym) has_rip_sym=TRUE;
    if(has_rip_sym) {
#ifdef AIWN_EXPERIMENTAL_ASSEMBLAIR
      if(masks) goto checked_unsupported;
#endif
      sz=0;
#ifdef AIWN_HAVE_HOLYC_X64_ENCODE
      if((flags&X86_ASMF_RAW_BUFFER)&&seg_size==64)
        sz=AsmTryAirRipMem(len,first_opc,modes,arg_cnt,dummy,asm_patches);
#endif
      if(sz<=0) {
        for(idx=0;idx<4;idx++)
          if(modes[idx]) { X86AddrModeDel(modes[idx]); modes[idx]=NULL; }
        tmp_to_fill=to_fill->next;
        while(tmp_to_fill!=to_fill) {
          if(!(tmp_to_fill->h->type&HTF_EXPORT))
            HashRemDel(tmp_to_fill->h,Fs->hash_table);
          tmp_to_fill=tmp_to_fill->next;
        }
        QueDel(asm_patches); Free(asm_patches);
        QueDel(to_fill); Free(to_fill); Free(buf);
#ifdef AIWN_HAVE_HOLYC_X64_ENCODE
        if(!(flags&X86_ASMF_RAW_BUFFER)||seg_size!=64)
          LexExcept(cc,"RIP-relative symbolic memory requires raw USE64 AsmBuf at ");
        LexExcept(cc,"Invalid RIP-relative symbolic memory instruction at ");
#else
        LexExcept(cc,"RIP-relative symbolic memory requires raw USE64 AsmBuf at ");
#endif
      }
      AddBytesToBuf(&buf,&len,sz,dummy);
      goto rip_mem_done;
    }
#ifdef AIWN_EXPERIMENTAL_ASSEMBLAIR
    if(masks) {
      // The new grammar has no legacy byte/layout obligations. Validate the
      // resolved operand record directly; unsupported instructions never
      // execute the legacy encoder or publish a partial raw block.
      sz=AsmTryNative(first_opc,modes,15,dummy,seg_size,row);
      if(!sz) goto checked_unsupported;
      nchecked++;
      goto add_asm_bytes;
    }
#endif
#ifdef AIWN_HAVE_HOLYC_X64_ROWS
    sz=AsmTryAirBaseMem64(first_opc,modes,dummy,seg_size);
    if(sz>0) goto add_asm_bytes;
    sz=AsmTryAirNativeRR(first_opc,modes,dummy,seg_size);
    if(sz<0) LexExcept(cc,"AH/CH/DH/BH cannot be encoded with a REX register at ");
    if(sz>0) goto add_asm_bytes;
    sz=AsmTryAirExtendedMov32(first_opc,modes,dummy,seg_size);
    if(sz<0) LexExcept(cc,"Extended MOV r32 immediate cannot be encoded at ");
    if(sz>0) goto add_asm_bytes;
    sz=AsmTryAirNativeRI(first_opc,modes,dummy,seg_size);
    if(sz>0) goto add_asm_bytes;
#endif
    best=NULL,best_sz=I64_MAX;
    for(opc=first_opc;opc;opc=opc->next) {
      if(!StrCmp(first_opc->str,opc->str))
       if(OpcodePassesModes(opc,modes,seg_size)) {
#ifdef AIWN_EXPERIMENTAL_ASSEMBLAIR
          U8 *size_buf=dummy;
#else
          U8 *size_buf=NULL;
#endif
#ifdef AIWN_HAVE_HOLYC_X64_ENCODE
          sz=0;
          if((flags&X86_ASMF_RAW_BUFFER) || (cc->htc.fun && modes[0] && modes[0]->one_local_symbol))
            sz=AsmTryAirLocalBranch(len,opc,modes,size_buf,NULL,seg_size);
          if(!sz)
#endif
            sz=X86EncodeOpcode(len,opc,modes,size_buf,NULL,seg_size);
	  //MOV R64,symbol must carry a full pointer.  Win64 data-heap
	  //addresses live above 4GiB and the default imm32 row would truncate
	  //them, so prefer the explicit R64/IMM64 row for symbolic operands.
	  //Plain constants keep the smallest encoding.
	  if(opc->arity==2&&
	     opc->operands[0].u8[0]==X86_OPERAND_R64&&
	     opc->operands[1].u8[0]==X86_OPERAND_IMM64&&
	     modes[1]->type==X86MT_IMM&&
	     (modes[1]->machine_code||modes[1]->sym_name[0]||
	      !(I32_MIN<=modes[1]->imm<=I32_MAX)))
	    sz=0;
	  if(sz<best_sz) {
	    best_sz=sz;
#ifdef AIWN_EXPERIMENTAL_ASSEMBLAIR
            if(0<sz<=15) MemCpy(chosen_bytes,dummy,sz);
#endif
	    best=opc;
	  }
        }
    }
    if(!best) {
      LexExcept(cc,"Invalid usage of opcode:");
      Free(buf);
      throw('Asm');
    }
#ifdef AIWN_HAVE_HOLYC_X64_ENCODE
    sz=0;
    if((flags&X86_ASMF_RAW_BUFFER) || (cc->htc.fun && modes[0] && modes[0]->one_local_symbol))
      sz=AsmTryAirLocalBranch(len,best,modes,dummy,asm_patches,seg_size);
    if(!sz) {
#endif
#ifdef AIWN_EXPERIMENTAL_ASSEMBLAIR
      if(0<best_sz<=15) MemCpy(dummy,chosen_bytes,best_sz);
      sz=AsmTryNative(best,modes,best_sz,dummy,seg_size,NULL);
      if(!sz)
#endif
        sz=X86EncodeOpcode(len,best,modes,dummy,asm_patches,seg_size);
#ifdef AIWN_HAVE_HOLYC_X64_ENCODE
    }
#endif
add_asm_bytes:
    AddBytesToBuf(&buf,&len,sz,dummy);
  } else if(cc->token==TK_IDENT&&cc->hash_entry&&cc->hash_entry->type&(HTT_ASM_KEYWORD|HTT_KEYWORD)) {
    if(!StrCmp(cc->hash_entry->str,"IMPORT")) {
//Stock AKW_IMPORT: declare names as unresolved exports, emit no bytes.
//This is positioned AT the keyword, so advance to the first symbol name.
      Lex(cc);
      while(cc->token&&cc->token!=';') {
        if(cc->token!=TK_IDENT)
          LexExcept(cc,"Expecting identifier at");
        exp=CAlloc(sizeof(CHashExport));
        exp->str=cc->cur_str;
        cc->cur_str=NULL; //Borrow the lexer's buffer before the next Lex
        exp->type=HTT_EXPORT_SYS_SYM|HTF_UNRESOLVED;
        HashAdd(exp,cc->htc.glbl_hash_table);
        exp->type|=HTF_IMPORT; //Stock sets this after HashAdd
        if(Lex(cc)==',') Lex(cc); //Skip comma, land on next name
      }
      if(cc->token!=';')
        LexExcept(cc,"Missing ';' at");
      Lex(cc);
    } else if(!StrCmp(cc->hash_entry->str,"BINFILE")) {
      if(Lex(cc)!=TK_STR)
        LexExcept(cc,"Expected a filename.");
      dir_fname=ExtDft(cc->cur_str,"BIN");
      if(!FileFind(dir_fname))
        LexExcept(cc,"File not found");
      fbuf=FileRead(dir_fname,&sz);
      AddBytesToBuf(&buf,&len,sz,fbuf);
      Free(fbuf);
      Free(dir_fname);
      if(Lex(cc)!=';')
        LexExcept(cc,"Missing ';' at ");
      Lex(cc);
    } else if(!StrCmp(cc->hash_entry->str,"ALIGN")) {
      dir_am=CAlloc(sizeof CX86AddrMode);
      Lex(cc);
      PrsAsmImm(cc,dir_am);
      if(dir_am->machine_code||dir_am->local_asm_undef_hash||
         dir_am->glbl_asm_undef_hash)
        LexExcept(cc,"ALIGN requires a constant at ");
      dir_align=dir_am->imm;
      Free(dir_am);
      if(dir_align<=0||dir_align&(dir_align-1))
        LexExcept(cc,"ALIGN must be power of two at ");
      dir_end=CeilU64(len,dir_align);
      if(cc->token!=',')
        LexExcept(cc,"Expecting ',' at ");
      Lex(cc);
      dir_am=CAlloc(sizeof CX86AddrMode);
      PrsAsmImm(cc,dir_am);
      if(dir_am->machine_code||dir_am->local_asm_undef_hash||
         dir_am->glbl_asm_undef_hash)
        LexExcept(cc,"ALIGN requires a constant at ");
      dir_fill=dir_am->imm;
      Free(dir_am);
      if(dir_end>len) {
        dir_pad=MAlloc(dir_end-len);
        MemSet(dir_pad,dir_fill,dir_end-len);
        AddBytesToBuf(&buf,&len,dir_end-len,dir_pad);
        Free(dir_pad);
      }
      if(cc->token==';') Lex(cc);
    } else if(!StrCmp(cc->hash_entry->str,"LIST")||
              !StrCmp(cc->hash_entry->str,"NOLIST")) {
      Lex(cc);
      if(cc->token==';') Lex(cc);
    } else if(!StrCmp(cc->hash_entry->str,"USE64")||
              !StrCmp(cc->hash_entry->str,"USE32")||
              !StrCmp(cc->hash_entry->str,"USE16")) {
      //USE16/USE32 set the default operand size for size-less operands
      //(e.g. MOV [RBP+8],1).  Address-size prefixes are intentionally not
      //emitted: long mode has no 16-bit addressing, and 0x67 would break
      //RBP-relative frame locals and RIP-relative @@label fixups.
      if(!StrCmp(cc->hash_entry->str,"USE16")) {
        seg_size=16;
        LexWarn(cc,"USE16: 16-bit operand size (address size stays 64-bit) at ");
      } else if(!StrCmp(cc->hash_entry->str,"USE32")) {
        seg_size=32;
        LexWarn(cc,"USE32: 32-bit operand size (address size stays 64-bit) at ");
      } else
        seg_size=64;
      Lex(cc);
      if(cc->token==';') Lex(cc);
    } else if(!StrCmp(cc->hash_entry->str,"DU8")) {
      sz=1;
duxx:
      Lex(cc);
//Perhaps is an unlinked label
      while(TRUE) {
        if(cc->token==TK_STR) {
	  idx=0;
	  while(tmp=cc->cur_str[idx++])
	    AddBytesToBuf(&buf,&len,sz,&tmp);
	  Lex(cc);
        } else {
	  tmp_mode=CAlloc(sizeof CX86AddrMode);
	  tmp_mode->type=X86MT_IMM;
	  PrsAsmImm(cc,tmp_mode);
	  patch=CAlloc(sizeof CAsmPatch);
	  patch->imm=tmp_mode;
	  patch->rip=len;
	  patch->sz=sz;
	  QueIns(patch,asm_patches);
	  tmp=0;
	  AddBytesToBuf(&buf,&len,sz,&tmp);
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
    Lex(cc);
asm_named_label:
    switch(cc->token) {
      start:
        exp=CAlloc(sizeof(CHashExport));
        HashSrcFileSet(cc,exp);
        exp->type=HTT_EXPORT_SYS_SYM;
        exp->val=len;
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
rip_mem_done:
  for(idx=0;idx!=4;idx++) {
    if(modes[idx]) {
      X86AddrModeDel(modes[idx]);
      modes[idx]=NULL;
    }
  }
  if(!one_ins) {
    if(cc->token!='}')
      goto enter;
#ifdef AIWN_EXPERIMENTAL_ASSEMBLAIR
    raw_end=cc->cur_buf_ptr;
#endif
    if(Lex(cc)!=';') {
      Lex(cc);
      QueDel(to_fill);
      Free(buf);
      LexExcept(cc,"Expected a ';'.");
    }
  }
fin:
#ifdef AIWN_EXPERIMENTAL_ASSEMBLAIR
  if(masks) {
    // The seventh mask declares the XMM clobbers. A six-mask header keeps the
    // historical all-XMM barrier, and the marker bit lets a new backend tell a
    // declared zero from an old frontend that never registered FPR data.
    I64 fpr_declared=masks[6]>=0;
    if(fpr_declared) {
      if(!__HC_AsmVerifyNativeFpr(masks,rows,nchecked,masks[6])) goto checked_invalid;
    } else if(!__HC_AsmVerifyNative(masks,rows,nchecked)) goto checked_invalid;
    // Pack the declared contract:
    // regs = inputs | outputs<<16 | clobbers<<32 | pinned_operands<<48,
    // meta = flags_in | flags_written<<8 | memory<<16 | valid<<24,
    //        and for a seventh mask fpr_clobbers<<32 | fpr_declared<<25.
    // Inputs and outputs are the operands' pinned registers; the allocator
    // must leave them for the asm instead of reusing them for other values.
    contract_regs=masks[0]|masks[1]<<16|masks[2]<<32|(masks[0]|masks[1])<<48;
    contract_meta=(masks[3]&0xff)|(masks[4]&0xff)<<8|(masks[5]&3)<<16|1<<24;
    if(fpr_declared) contract_meta|=((masks[6]&0xffff)<<32)|(1<<25);
  }
  // Default contract: a plain asm block stays volatile and opaque, but when
  // every statement is typed and the source span is exact, infer its masks
  // from the data dependencies and check the block against them.
  if(!masks && raw_start && raw_end>raw_start && cc->lex_include_stk==raw_file) {
    I64 summary[9],status,hashed=FALSE,*q;
    // The token cursor may already be past "};"; the block ends at its first
    // closing brace.
    for(q=raw_start;q<raw_end;q++)
      if(*q=='}') {
        raw_end=q;
        break;
      }
    while(raw_end>raw_start&&(raw_end[-1]==' '||raw_end[-1]=='\n'||
          raw_end[-1]=='\t'||raw_end[-1]=='\r'))
      raw_end--;
    for(q=raw_start;q<raw_end;q++)
      if(*q=='#') {
        hashed=TRUE;
        break;
      }
    if(!hashed && raw_end>raw_start) {
      status=__HC_AsmCheckInline(0,raw_start,raw_end-raw_start,summary);
      // UNMODELED (2) and OPAQUE (3) effects are incomplete: keep no contract.
      if(status!=2&&status!=3) {
        contract_regs=summary[0]|summary[1]<<32;
        contract_meta=(summary[3]&1)|(summary[4]&0xff)<<8|(summary[6]&3)<<16|1<<24;
      }
      // STACK_WRITE (5), GPR_READ (6, only RSP/RBP here), CONTROL (4),
      // UNMODELED (2) and OPAQUE (3) are ordinary TempleOS asm shapes, not
      // contract violations.
      if(status==1||status>=7)
        PrintErr("WARN: assemblair legacy asm contract status %d at instruction %d\n",
                 status,summary[7]);
    }
  }
#endif
  if(cc->flags&CCF_AOT_COMPILE) {
//AOT relocations are now fully supported: Rust leaves symbol sites zeroed and
//the writer emits IET entries keyed by name for the loader.  Frame-locals and
//relative labels are position-independent.  Only exported labels (::) still
//need a module-level IET export record this path lacks.
    Bool bad=FALSE;
    patch=asm_patches->next;
    while(patch!=asm_patches) {
      if(patch->imm&&!patch->imm->local_asm_undef_hash&&!patch->is_rel) {
        //A frame-local (&v[RBP]) is position-independent; a defined symbol
        //has its name captured by value for an IET entry.
        I64 is_frame=FALSE;
        CAsmUndefHash *fh=patch->imm->glbl_asm_undef_hash;
        if(fh&&cc->htc.fun) {
          I64 fl=StrLen(cc->htc.fun->str);
          if(!StrNCmp(fh->hash->str,cc->htc.fun->str,fl)&&
             fh->hash->str[fl]=='.'&&
             MemberFind(fh->hash->str+fl+1,cc->htc.fun))
            is_frame=TRUE;
        }
        //A plain constant immediate has no hash and no captured name -- allow.
        //A defined/imported symbol has a captured name (IET handles it).
        if(fh&&!is_frame&&!patch->imm->sym_name[0])
          bad=TRUE;
      }
      patch=patch->next;
    }
    tmp_to_fill=to_fill->next;
    while(tmp_to_fill!=to_fill) {
      if(tmp_to_fill->h->type&HTF_EXPORT)
        bad=TRUE;
      tmp_to_fill=tmp_to_fill->next;
    }
    if(bad) {
      QueDel(to_fill);
      Free(buf);
      LexExcept(cc,"AOT asm has an unsupported patch/export at ");
    }
  }
  //Resolve symbolic operands and serialize the relocations while the patch
  //queues are still owned by this function.  The C IR only needs the flat
  //array plus the byte buffer; final address arithmetic happens in Rust.
  //Patch-free blobs (PAUSE/NOP) produce no records and keep the movabs path.
  //AsmBuf instead binds its labels to the final buffer address below.
  if(!(flags&X86_ASMF_RAW_BUFFER)) {
    I64 nreloc;
    U8 *relocs=AsmSerializeRelocs(cc,asm_patches,to_fill,&nreloc);
    __HC_AsmRelocRegister(buf,relocs,nreloc);
  }
  ret_blob=CAlloc(sizeof CAiwniosAOTBlob);
  ret_blob->to_fill=QueCopy(to_fill);
  ret_blob->asm_patches=QueCopy(asm_patches);
  Free(to_fill);
  Free(asm_patches);
  ret_blob->len=len;  
  ret_blob->data=buf;
#ifdef AIWN_EXPERIMENTAL_ASSEMBLAIR
  // Register the packed contract against the emitted bytes; the AIR backend
  // consumes it by data pointer, so no CIRNode payload is involved.
  __HC_AsmContractRegister(ret_blob->data(I64),contract_regs,contract_meta);
#endif
  return ret_blob;
#ifdef AIWN_HAVE_HOLYC_X64_ROWS
bad_vex_operands:
  for(idx=0;idx<4;idx++)
    if(modes[idx]) X86AddrModeDel(modes[idx]);
  tmp_to_fill=to_fill->next;
  while(tmp_to_fill!=to_fill) {
    if(!(tmp_to_fill->h->type&HTF_EXPORT))
      HashRemDel(tmp_to_fill->h,Fs->hash_table);
    tmp_to_fill=tmp_to_fill->next;
  }
  QueDel(asm_patches); Free(asm_patches);
  QueDel(to_fill); Free(to_fill); Free(buf);
#ifdef AIWN_EXPERIMENTAL_ASSEMBLAIR
  LexExcept(cc,"Expected a verified USE64 VEX form with supported operands at ");
#else
  LexExcept(cc,"Expected a verified USE64 VEX form with three same-width XMM or YMM registers at ");
#endif
  return NULL;
#endif
#ifdef AIWN_EXPERIMENTAL_ASSEMBLAIR
checked_unsupported:
  for(idx=0;idx<4;idx++)
    if(modes[idx]) X86AddrModeDel(modes[idx]);
  nchecked=-1;
checked_invalid:
  QueDel(asm_patches); Free(asm_patches);
  QueDel(to_fill); Free(to_fill); Free(buf);
  if(nchecked==-1)
    LexExcept(cc,"Unsupported instruction, operand or label in checked asm at ");
  LexExcept(cc,"Checked asm effect contract failed at ");
  return NULL;
#endif
}
#ifdef AIWN_EXPERIMENTAL_ASSEMBLAIR
CAiwniosAOTBlob *PrsAsmBlk(CCmpCtrl *cc,I64 flags=0) {
  return PrsAsmBlkImpl(cc,flags,NULL,NULL);
}
// Explicit extension of the asm statement; allocate validation storage only
// in this non-recurring wrapper, never in every legacy assembler invocation.
CAiwniosAOTBlob *PrsAsmChecked(CCmpCtrl *cc) {
  I64 masks[7],rows[448],n,pins=0;
  CMemberLst *m;
  if(!cc->htc.fun || cc->lock_cnt)
    LexExcept(cc,"Checked asm requires an unlocked function statement at ");
  for(n=0;n<6;n++) {
    if(Lex(cc)!=TK_I64)
      LexExcept(cc,"Expected an integer effect mask in checked asm at ");
    masks[n]=cc->cur_i64;
    Lex(cc);
    if(n<5 && cc->token!=',')
      LexExcept(cc,"Expected six comma-separated checked asm masks at ");
  }
  // An optional seventh mask declares the XMM clobbers. Its absence keeps the
  // historical all-XMM barrier instead of claiming the block is XMM-free.
  masks[6]=-1;
  if(cc->token==',') {
    Lex(cc);
    if(cc->token!=TK_I64)
      LexExcept(cc,"Expected an integer XMM clobber mask in checked asm at ");
    masks[6]=cc->cur_i64;
    Lex(cc);
    if(masks[6]<0||masks[6]>0xffff)
      LexExcept(cc,"Checked asm XMM clobber mask is 16 bits at ");
  }
  // Raw inline asm already synchronizes explicit frame-backed register
  // variables. Do not promise new allocation, ABI saves or live flag inputs.
  for(m=cc->htc.fun->member_lst_and_root;m;m=m->next)
    if(0<=m->reg<16) {
      if((masks[0]|masks[1])&pins&(1<<m->reg))
        LexExcept(cc,"Checked asm register binding is ambiguous at ");
      pins|=1<<m->reg;
    }
  if((masks[0]|masks[1]|masks[2])&0x30)
    LexExcept(cc,"Checked asm cannot declare the stack or frame pointer at ");
  if((masks[0]|masks[1])&~pins)
    LexExcept(cc,"Checked asm inputs and outputs need explicit register variables at ");
  if((masks[2]&~7) || (masks[2]&pins))
    LexExcept(cc,"Checked asm clobbers require unpinned RAX, RCX or RDX at ");
  if(masks[3])
    LexExcept(cc,"Checked asm cannot import flags across statements at ");
  if(cc->token!=')' || Lex(cc)!='{')
    LexExcept(cc,"Expected a checked asm block at ");
  Lex(cc);
  return PrsAsmBlkImpl(cc,0,masks,rows);
}
#endif
#ifdef AIWN_HAVE_HOLYC_X64_ROWS
#ifdef AIWN_EXPERIMENTAL_ASSEMBLAIR
// Match a fresh AsmBuf CmpCtrl's Lex lookup without touching use_cnt on a
// speculative result. In particular, never expand guest macros twice.
static CHash *AsmBufFind(U8 *name) {
  CHashTable *table=Fs->hash_table;
  CHash *h;
  while(table) {
    for(h=*HashBucketFind(name,table);h;h=h->next)
      if(h->type&(HTG_TYPE_MASK-HTT_IMPORT_SYS_SYM) && !StrCmp(h->str,name))
        return h;
    table=table->next;
  }
  return NULL;
}
static U8 *AsmBufNative(U8 *text,I64 *len) {
  U8 bytes[48],name[32],*ret;
  I64 ids[103],size,i,*id;
  CHash *h,*matched[34];
  CX86Opcode *opc;
  CHashReg *rg;
  if(x64_native_rr_disabled) return NULL;
  size=__HC_AsmBufNative(text,bytes,ids);
  if(size<=0 || size>48 || ids[0]<5 || ids[0]>34) return NULL;
  for(i=0;i<ids[0];i++) {
    id=&ids[1+3*i];
    MemCpy(name,text+id[0],id[1]);
    name[id[1]]=0;
    matched[i]=h=AsmBufFind(name);
    if(h && h->type&HTT_DEFINE_STR) return NULL;
    switch(id[2]) {
      case 0: // Only the actual outer asm keyword, never a guest symbol.
        if(!h || !(h->type&HTT_KEYWORD)) return NULL;
        break;
      case 1:
        if(!h || !(h->type&(HTT_KEYWORD|HTT_ASM_KEYWORD)) || h->type&HTT_OPCODE)
          return NULL;
        break;
      case 2: // Only names not bound at all, or the legacy two-operand row.
        if(h) {
          if(!(h->type&HTT_OPCODE)) return NULL;
          opc=h;
          if(opc->arity!=2 || opc->vex<=0) return NULL;
        }
        break;
      case 3: // The guest admits YMM only when it does not shadow a symbol.
        if(h) return NULL;
        break;
      default:
        if(!h || !(h->type&HTT_REG) || h->type&(HTT_CLASS|HTT_INTERNAL_TYPE)) return NULL;
        rg=h;
        if(rg->reg_type!=REGT_XMM || rg->reg_num!=id[2]-4) return NULL;
    }
  }
  ret=MAlloc(64);
  MemCpy(ret,bytes,size);
  *len=size;
  // For this no-expression subset, Lex would touch each bound identifier
  // once. Apply those counts only after all names have passed validation.
  for(i=0;i<ids[0];i++)
    if(matched[i]) matched[i]->use_cnt++;
  return ret;
}
#endif
#endif

// Assemble a textual x86-64 `asm { ... };` block into raw bytes.  The
// returned buffer is owned by the caller (Free it); patch queues and the
// blob wrapper are released here.  This is the reusable form of AsmTest().
U8 *AsmBuf(U8 *text,I64 *len) {
  CAiwniosAOTBlob *blob;
  U8 *ret;
  CCmpCtrl *cctrl;
#ifdef AIWN_HAVE_HOLYC_X64_ROWS
#ifdef AIWN_EXPERIMENTAL_ASSEMBLAIR
  if(ret=AsmBufNative(text,len)) return ret;
#endif
#endif
  cctrl=CmpCtrlNew(text,CCF_DONT_FREE_BUF,"ASM.HC");
  Lex(cctrl);
  blob=PrsAsmBlk(cctrl,X86_ASMF_RAW_BUFFER);
  ret=blob->data;
  JITFixupAiwniosAOTBlob(cctrl,blob,ret);
  CmpCtrlDel(cctrl);
  *len=blob->len;
  QueDel(blob->asm_patches);
  QueDel(blob->to_fill);
  Free(blob->asm_patches);
  Free(blob->to_fill);
  Free(blob);
  return ret;
}

// Disassemble a raw byte buffer to a CDoc (DocPut prints to the screen).
U0 DisasmBuf(CDoc *doc,U8 *bytes,I64 len) {
  U8 *ptr=bytes,*en=bytes+len;
  while(ptr<en)
    ptr=DisasOpc(doc,ptr);
}

U8 *AsmTest() {
  U8 *ret,*oret;
  CAiwniosAOTBlob *blob;
  CCmpCtrl *cctrl=CmpCtrlNew(
//Mirrors http://ref.x86asm.net/coder64-abc.html
"asm {\n"
"NOTHING0::"
"MOV RBX,[RAX]\n"
"NOTHING::\n"
"ADC U8 [RAX],AL\n"
"ADC U16 [RAX],AX\n"
"ADC AL,U8 [RAX]\n"
"ADC AX,U16 [RAX]\n"
"ADC AL,1\n"
"ADC RAX,0x123\n"
"ADC U8 [RAX],1\n"
"ADC U16 [RAX],0x123\n"
"ADC U16 [RAX],1\n"

"ADD U8 [RAX],AL\n"
"ADD U16 [RAX],AX\n"
"ADD AL,U8 [RAX]\n"
"ADD AX,U16 [RAX]\n"
"ADD AL,1\n"
"ADD RAX,0x123\n"
"ADD U8 [RAX],1\n"
"ADD U16 [RAX],0x123\n"
"ADD U16 [RAX],1\n"

"ADDSD XMM0,U64 [RAX]\n"
"ADDSS XMM0,U32 [RAX]\n"
"ADDSD XMM0,XMM14\n"

"AND U8 [RAX],AL\n"
"AND U16 [RAX],AX\n"
"AND AL,U8 [RAX]\n"
"AND AX,U16 [RAX]\n"
"AND AL,1\n"
"AND RAX,0x123\n"
"AND U8 [RAX],1\n"
"AND U16 [RAX],0x123\n"
"AND U16 [RAX],1\n"

"BSR R15,U64 [RAX]\n"
"BSF R15,U64 [RAX]\n"
"BSWAP R15\n"
"BT U64 [RAX],R15\n"
"BT U64 [RAX],3\n" //TODOlock check
"BTR U64 [RAX],R15\n"
"BTR U64 [RAX],3\n"
"BTC U64 [RAX],R15\n"
"BTC U64 [RAX],3\n"
"CALL NOTHING\n"
"CALL U64 [RAX]\n"
"CBW\n"
"CWDE\n"
"CDQE\n"
"CLC\n"
"CLD\n"
"CLFLUSH U8 [RAX]\n"
"CLI\n"
"CMC\n"

"CMOVB RAX,U64 [RAX]\n"
"CMOVNA RAX,U64 [RAX]\n"
"CMOVNGE RAX,U64 [RAX]\n"
"CMOVNC RAX,U64 [RAX]\n"
"CMOVA RAX,U64 [RAX]\n"
"CMOVGE RAX,U64 [RAX]\n"
"CMOVG RAX,U64 [RAX]\n"
"CMOVNO RAX,U64 [RAX]\n"
"CMOVNP RAX,U64 [RAX]\n"
"CMOVNS RAX,U64 [RAX]\n"
"CMOVNZ RAX,U64 [RAX]\n"
"CMOVO RAX,U64 [RAX]\n"
"CMOVP RAX,U64 [RAX]\n"
"CMOVS RAX,U64 [RAX]\n"
"CMOVZ RAX,U64 [RAX]\n"

"CMPU8 [RAX],AL\n"
"CMPU16 [RAX],AX\n"
"CMPAL,U8 [RAX]\n"
"CMPAX,U16 [RAX]\n"
"CMPAL,1\n"
"CMPRAX,0x123\n"
"CMPRAX,1\n"

"CMPSB\n"
"CMPSW\n"
"CMPSD\n"
"CMPSQ\n"

"CMPSD2 XMM1,XMM2,3\n"
"CMPSS2 XMM1,XMM2,3\n"

"CMPXCHG U8 [RAX],AL,BL\n"
"CMPXCHG U16 [RAX],AX,BX\n"

"CMPXCHG8B U64 [RAX],EAX,EDX\n"

"COMISD XMM15,U64 [RAX]\n"
"COMISS XMM15,U32 [RAX]\n"
"CVTSD2SI R15,XMM15\n"
"CVTSD2SS XMM15,XMM15\n"
"CVTSI2SS XMM15,R15\n"
"CVTSI2SD XMM15,R15\n"
"CVTSS2SI R15,XMM15\n"
"CVTTSD2SI R15,XMM15\n"
"CVTTSS2SI R15,XMM15\n"
"CWD\n"
"CDQ\n"
"CQO\n"
"DEC U8 0x123[RAX]\n"
"DEC U64 0x123[RAX]\n"
"DIV U8 0x123[RAX]\n"
"DIV U64 0x123[RAX]\n"
"DIVSD XMM15,XMM15\n"
"DIVSS XMM15,XMM15\n"
"ENTER 100,3\n"
"EXTRACTPS EAX,XMM15,3\n"
"F2XM1\n"
"FABS \n"
"FADD ST0,ST1\n"
"FADD ST0,U32 [RBX]\n"
"FADD ST0,U64 [RBX]\n"
"FADD ST2,ST0\n"
"FADDP ST2,ST0\n"
"FADDP ST1,ST0\n"
"FCHS\n"
"FCLEX\n"
"FCMOVB ST0,ST1\n"
"FCMOVBE ST0,ST1\n"
"FCMOVNB ST0,ST1\n"
"FCMOVNBE ST0,ST1\n"
"FCMOVNE ST0,ST1\n"
"FCMOVNU ST0,ST1\n"
"FCMOVU ST0,ST1\n"
"FCOM ST0,ST2\n"
"FCOM2 ST0,ST2\n"
"FCOMI ST0,ST2\n"
"FCOMIP ST0,ST2\n"
"FCOMP ST0,ST2\n"
"FCOMP ST0,U64 [RAX]\n"
"FCOMPP\n"
"FCOS\n"
"FDECSTP\n"
"FDIV ST0,U32 [RAX]\n"
"FDIV ST0,U64 [RAX]\n"
"FDIV ST0,ST2\n"
"FDIVR ST0,U32 [RAX]\n"
"FDIVR ST0,U64 [RAX]\n"
"FDIVR ST2,ST0\n"
"FFREE ST2\n"
"FIADD ST0,U16 [RAX]\n"
"FIADD ST0,U32 [RAX]\n"
"FIDIVR ST0,U16 [RAX]\n"
"FIDIVR ST0,U32 [RAX]\n"
"FIDIV ST0,U16 [RAX]\n"
"FIDIV ST0,U32 [RAX]\n"
"FILD ST0,U32 [RAX]\n"
"FILD ST0,U16 [RAX]\n"
"FILD ST0,U64 [RAX]\n"
"FIMUL ST0,U16 [RAX]\n"
"FIMUL ST0,U32 [RAX]\n"
"FINCSTP\n"
"FINIT\n"
"FISTP U16 [RAX]\n"
"FISTP U32 [RAX]\n"
"FISTP U64 [RAX]\n"
"FIST U16 [RAX]\n"
"FIST U32 [RAX]\n"
"FISUB ST0,U16 [RAX]\n"
"FISUB ST0,U32 [RAX]\n"
"FISUBR ST0,U16 [RAX]\n"
"FISUBR ST0,U32 [RAX]\n"
"FLD ST0,U32 [RAX]\n"
"FLD ST0,U64 [RAX]\n"
"FLDCW U16[RAX]\n"
"FLDL2E\n"
"FLDL2T\n"
"FLDLG2\n"
"FLDLN2\n"
"FLDPI\n"
"FLDZ\n"
"FMUL ST0,U32 [RAX]\n"
"FMUL ST0,ST1\n"
"FMUL ST0,U64 [RAX]\n"
"FNCLEX\n"
"FNINIT\n"
"FNSTCW U16 [RAX]\n" 
"FNSTSW U16 [RAX]\n"
"FPATAN\n"
"FPREM\n"
"FPREM1\n"
"FPTAN\n"
"FRNDINT\n"
"FSIN\n"
"FSINCOS\n"
"FSQRT\n"
"FST U64 [RAX],ST0\n"
"FST U64 [RAX],ST0\n"
"FST ST0,ST1\n"
"FSTCW U16 [RAX]\n"
"FSTP U32 [RAX],ST0\n"
"FSTP U64 [RAX],ST0\n"
"FSTP ST0,ST1\n"
"FSTSW U16 [RAX]\n"
"FSUB ST0,U32[RAX]\n"
"FSUB ST0,U64 [RAX]\n"
"FSUB ST0,ST2\n"
"FSUBP ST2,ST0\n"
"FSUBR ST0,U32[RAX]\n"
"FSUBR ST0,U64 [RAX]\n"
"FSUBR ST0,ST2\n"
"FSUBRP ST2,ST0\n"
"FTST\n"
"FUCOM ST0,ST2\n"
"FUCOMI ST0,ST2\n"
"FUCOMIP ST0,ST2\n"
"FUCOMP ST0,ST2\n"
"FUCOMPP\n"
"FXCH ST0,ST2\n"
"FXTRACT\n"
"IDIV U8[RAX]\n"
"IDIV U64[RAX]\n"
"IMUL3 RDX,RBX,3\n"
"IMUL3 RDX,RBX,300\n"
"IMUL U8 [RAX]\n"
"IMUL U64 [RAX]\n"
"IMUL2 RBX,U64 [RAX]\n"
"IN AL,3\n"
"IN EAX,3\n"
"IN AL,DX\n"
"IN EAX,DX\n"
"INC U8 [RAX]\n"
"INC U64 [RAX]\n"
"INSB\n"
"INSW\n"
"INSD\n"
"INSERTPS XMM15,U32 [RAX],3\n"
"INSERTPS XMM15,XMM14,3\n"
"INT3\n"
"INT 100\n"
"INVD\n"
"IRET\n"
"IRETD\n"
"IRETQ\n"
"@@jc: JC@@jc\n"
"@@jna: JNA @@jna\n"
"@@jnge: JNGE @@jnge\n"
"@@jng: JNG @@jng\n"
"@@jmp: JMP @@jmp\n"
"JMP U32 [RAX]\n"
"JMP U64 [RAX]\n"
"@@jnc: JNC@@jnc\n"
"@@ja: JA@@ja\n"
"@@jge: JGE@@jge\n"
"@@jg: JG@@jg\n"
"@@jno: JNO@@jno\n"
"@@jpo: JPO@@jpo\n"
"@@jns: JNS@@jns\n"
"@@jnz: JNZ@@jnz\n"
"@@jo: JO@@jo\n"
"@@je: JE@@je\n"
"LAHF\n"
"LAR AX,U16 [RAX]\n"
"LEARAX,U64[R15+R15*8]\n"
"LEAVE\n"
"LFENCE\n"
"LODSB\n"
"LODSW\n"
"LODSD\n"
"LODSQ\n"
"LSLRBX,RDX\n"
"MAXSD XMM14,XMM1\n"
"MAXSS XMM14,XMM1\n"
"MFENCE\n"
"MINSD XMM14,XMM1\n"
"MINSS XMM14,XMM1\n"
"MOVU8 [RAX],R15L\n"
"MOVU64 [RAX],R15\n"
"MOVU16 [RAX],FS\n"
"MOVFS,U16 [RAX]\n"
"MOVAL,U8 [0x1122334]\n"
"MOVRAX,U64 [0x1122334]\n"
"MOVU8 [0x1122334],AL\n"
"MOVU64 [0x1122334],RAX\n"
"MOVR15L,1\n"
"MOVR15,0x123\n"
"MOVR15,0x1\n"
"MOVR15D,0x12\n"
"MOVBEU64 [R15],R14\n"
"MOVBER14,U64 [R15]\n"
"MOVQ MM0,RAX\n"
"MOVD MM0,EAX\n"
"MOVQ XMM15,RAX\n"
"MOVD MM7,EAX\n"
"MOVQ U64 [RAX],MM0\n"
"MOVD U32 [RAX],MM0\n"
"MOVQ U64 [RAX],XMM15\n"
"MOVD U32 [RAX],XMM15\n"
"MOVDDUP XMM15,U64 [RAX]\n"
"MOVDQ2Q MM7,XMM15\n"
"MOVHLPS XMM0,XMM1\n"
"MOVHPD U64 [RAX],XMM15\n"
"MOVHPD XMM15,U64 [RAX]\n"
"MOVHPS U64 [RAX],XMM15\n"
"MOVHPS XMM15,U64 [RAX]\n"
"MOVLPD XMM15,U64 [RAX]\n"
"MOVLPD U64 [RAX],XMM15\n"
"MOVLPS XMM15,U64 [RAX]\n"
"MOVLPS U64 [RAX],XMM15\n"
"MOVMSKPD RAX,XMM15\n"
"MOVMSKPS RAX,XMM15\n"
"MOVNTI  U64[RAX],R15\n"
"MOVQ2DQ XMM10,MM5\n"
"MOVSB\n"
"MOVSW\n"
"MOVSD\n"
"MOVSQ\n"
"MOVSD2 XMM15,U64 [RAX]\n"
"MOVSD2 U64 [RAX],XMM15\n"
"MOVSHDUP XMM15,U64 [RAX]\n"
"MOVSLDUP XMM15,U64 [RAX]\n"
"MOVSS XMM15,U32 [RAX]\n"
"MOVSS U32 [RAX],XMM15\n"
"MOVSX RAX,U8 [RAX]\n"
"MOVSX EAX,U16 [RAX]\n"
"MOVSXD RAX,U32 [RAX]\n"
"MOVZX RAX,U8 [RAX]\n"
"MOVZX EAX,U16 [RAX]\n"
"MUL U8 [RAX]\n"
"MUL U64 [RAX]\n"
"MULSS XMM15,U32 [RAX]\n"
"MULSD XMM15,U64 [RAX]\n"
"NEG U8 [RAX]\n"
"NEG U64 [RAX]\n"
"NOP\n"
"OR U8 [RAX],AL\n"
"OR U64 [RAX],RAX\n"
"OR AL,U8 [RAX]\n"
"OR RAX,U64 [RAX]\n"
"OR AL,1\n"
"OR RAX,0x123\n"
"OR RAX,1\n"
"OR BL,1\n"
"OR RBX,0x123\n"
"OR RBX,1\n"
"OUT 1,AL\n"
"OUT 1,EAX\n"
"OUT DX,AL\n"
"OUT DX,EAX\n"
"OUTSB\n"
"OUTSW\n"
"OUTSD\n"
"PACKSSDW MM7,MM7\n"
"PACKUSWB MM7,MM7\n"
"PADDB MM7,U64 [RAX]\n"
"PADDD MM7,U64 [RAX]\n"
"PADDQ MM7,U64 [RAX]\n"
"PADDSB MM7,U64 [RAX]\n"
"PADDSW MM7,U64 [RAX]\n"
"PADDW MM7,U64 [RAX]\n"
//"PALIGNR MM7,U64 [RAX]\n"
"PAND MM7,U64 [RAX]\n"
"PANDN MM7,U64 [RAX]\n"
"PAUSE\n"
"PAVGB MM7,U64 [RAX]\n"
"PAVGW MM7,U64 [RAX]\n"
"PCMPEQB MM7,U64 [RAX]\n"
"PCMPEQD MM7,U64 [RAX]\n"
"PCMPEQW MM7,U64 [RAX]\n"
"PCMPGTB MM7,U64 [RAX]\n"
"PCMPGTDMM7,U64 [RAX]\n"
"PCMPGTWMM7,U64 [RAX]\n"
"PEXTRB U8 [RAX],XMM15,3\n"
"PEXTRD EAX,XMM15,3\n"
"PEXTRQ RAX,XMM15,3\n"
"PINSRB XMM15,U8 [RAX],3\n"
"PINSRD XMM15,EAX,3\n"
"PINSRQ XMM15,RAX,3\n"
"PINSRW XMM15,U16[RAX],3\n"
"PMADDWD MM7,U64 [RAX]\n"
"PMAXSW MM7,U64 [RAX]\n"
"PMAXUB MM7,U64 [RAX]\n"
"PMINSW MM7,U64 [RAX]\n"
"PMINUB MM7,U64 [RAX]\n"
"PMOVMSKB RAX,MM7\n"
"PMULHUW MM7,U64[RAX]\n"
"PMULHW MM7,U64[RAX]\n"
"PMULLW MM7,U64[RAX]\n"
"PMULUDQ MM7,U64 [RAX]\n"
"POP R15\n"
"POP U32 [RAX]\n"
"POP U64 [RAX]\n"
"POPCNT RAX,U64[RAX]\n"
"POPF\n"
"PORMM7,U64[RAX]\n"
"PREFETCHNTA U8 [RAX]\n"
//"PREFETCHNT0 U8 [RAX]\n"
//"PREFETCHNT1 U8 [RAX]\n"
//"PREFETCHNT2 U8 [RAX]\n"
"PSADBW MM7,U64 [RAX]\n"
"PSADBW MM7,U64 [RAX]\n"
"PSLLD MM7,3\n"
"PSLLD XMM7,3\n"
"PSLLD MM7,U64 [RAX]\n"
"PSLLQ MM7,3\n"
"PSLLQ XMM7,3\n"
"PSLLQ MM7,U64 [RAX]\n"
"PSLLW MM7,3\n"
"PSLLW XMM7,3\n"
"PSLLW MM7,U64 [RAX]\n"
"PSRAD MM7,3\n"
"PSRAD XMM7,3\n"
"PSRAD MM7,U64 [RAX]\n"
"PSRAW MM7,3\n"
"PSRAW XMM7,3\n"
"PSRAW MM7,U64 [RAX]\n"
"PSRLD MM7,3\n"
"PSRLD XMM7,3\n"
"PSRLD MM7,U64 [RAX]\n"
"PSRLDQ XMM7,3\n"
"PSRLQ MM7,3\n"
"PSRLQ XMM7,3\n"
"PSRLQ MM7,U64 [RAX]\n"
"PSRLW MM7,3\n"
"PSRLW XMM7,3\n"
"PSRLW MM7,U64 [RAX]\n"
"PSUBB MM7,U64 [RAX]\n"
"PSUBW MM7,U64 [RAX]\n"
"PSUBD MM7,U64 [RAX]\n"
"PSUBQ MM7,U64 [RAX]\n"
"PSUBSB MM7,U64 [RAX]\n"
"PSUBSW MM7,U64 [RAX]\n"
"PSUBUSB MM7,U64 [RAX]\n"
"PSUBUSW MM7,U64 [RAX]\n"
"PUNPCKHBW MM7,U64 [RAX]\n"
"PUNPCKHDQ MM7,U64 [RAX]\n"
"PUNPCKHWD MM7,U64 [RAX]\n"
"PUNPCKLBW MM7,U64 [RAX]\n"
"PUNPCKLDQ MM7,U64 [RAX]\n"
"PUNPCKLWD MM7,U64 [RAX]\n"
"PUSH U64[RAX]\n"
"PUSH 0x1122\n"
"PUSH 0x11223344\n"
"PUSH 8\n"
"PUSH U32[RAX]\n"
"PUSHFQ\n"
"PXOR MM7,U64 [RAX]\n"
"RCL BL,2\n"
"RCL BX,2\n"
"RCL BL,1\n"
"RCL BX,1\n"
"RCL BL,CL\n"
"RCL BX,CL\n"
"RCPSS XMM1,XMM2\n"
"RCR BL,2\n"
"RCR BX,2\n"
"RCR BL,1\n"
"RCR BX,1\n"
"RCR BL,CL\n"
"RCR BX,CL\n"
"RET1 16\n"
"ROL BL,2\n"
"ROL BX,2\n"
"ROL BL,1\n"
"ROL BX,1\n"
"ROL BL,CL\n"
"ROL BX,CL\n"
"ROR BL,2\n"
"ROR BX,2\n"
"ROR BL,1\n"
"ROR BX,1\n"
"ROR BL,CL\n"
"ROR BX,CL\n"
"ROUNDSD XMM1,XMM2,3\n"
"ROUNDSS XMM1,U32 [RAX],3\n"
"RSQRTSS XMM1,U32 [RAX]\n"
"SAL BL,3\n"
"SAL BX,3\n"
"SAL BL,1\n"
"SAL BX,1\n"
"SAL BL,CL\n"
"SAL BX,CL\n"
"SAR BL,3\n"
"SAR BX,3\n"
"SAR BL,1\n"
"SAR BX,1\n"
"SAR BL,CL\n"
"SAR BX,CL\n"
"SBB U8 [RAX],AL\n"
"SBB U16 [RAX],AX\n"
"SBB AL,U8 [RAX]\n"
"SBB AX,U16 [RAX]\n"
"SBB AL,1\n"
"SBB RAX,0x123\n"
"SBB U8 [RAX],1\n"
"SBB U16 [RAX],0x123\n"
"SBB U16 [RAX],1\n"
"SCASB\n"
"SCASD\n"
"SCASQ\n"
"SCASW\n"
"SETC AL\n"
"SETNA AL\n"
"SETNGE AL\n"
"SETNG AL\n"
"SETNC AL\n"
"SETA AL\n"
"SETGE AL\n"
"SETG AL\n"
"SETNO AL\n"
"SETPO AL\n"
"SETNS AL\n"
"SETNE AL\n"
"SETO AL\n"
"SETPE AL\n"
"SETS AL\n"
"SETE AL\n"
//"SFENCE\n"
"SHLD U16 [RAX],AX,3\n"
"SHLD U16 [RAX],AX,CL\n"
"SHR BL,3\n"
"SHR BX,3\n"
"SHR BL,1\n"
"SHR BX,1\n"
"SHR BL,CL\n"
"SHR BX,CL\n"
"SQRTSD XMM7,U64[RAX]\n"
"SQRTSS XMM7,U32[RAX]\n"
"STI\n"
"STD\n"
"STC\n"
"STOSB\n"
"STOSD\n"
"STOSW\n"
"STOSQ\n"
"SUB U8 [RAX],AL\n"
"SUB U16 [RAX],AX\n"
"SUB AL,U8 [RAX]\n"
"SUB AX,U16 [RAX]\n"
"SUB AL,1\n"
"SUB RAX,0x123\n"
"SUB U8 [RAX],1\n"
"SUB U16 [RAX],0x123\n"
"SUB U16 [RAX],1\n"
"SUBSD XMM15,U64 [RAX]\n"
"SUBSS XMM15,U32 [RAX]\n"
"TEST U8 [RAX],AL\n"
"TEST U16 [RAX],AX\n"
"TEST AL,1\n"
"TEST RAX,0x123\n"
"TEST U8 [RAX],1\n"
"TEST U16 [RAX],0x123\n"
"TEST U16 [RAX],1\n"
"UCOMISD XMM15,U64 [RAX]\n"
"UCOMISS XMM15,U32 [RAX]\n"
"UNPCKHPS XMM15,U64 [RAX]"
"VERR U16 [RAX]\n"
"VERW U16 [RAX]\n"
"WBINVD\n"
"XADDU8 [RAX],BL\n"
"XADDU16 [RAX],BX\n"
"XCHG BL,U8 [RAX]\n"
"XCHG AX,U16 [RAX]\n"
"XCHG R15,RAX\n"
"XLATB\n"
"XOR U8 [RAX],AL\n"
"XOR U16 [RAX],AX\n"
"XOR AL,U8 [RAX]\n"
"XOR AX,U16 [RAX]\n"
"XOR AL,1\n"
"XOR RAX,0x123\n"
"XOR U8 [RAX],1\n"
"XOR U16 [RAX],0x123\n"
"XOR U16 [RAX],1\n"
"_ONION::\n"
"MOV RAX,123\n"
"RET\n"
"_NOTHING2::"
"MOVRAX,U64 0[RSP]\n"
"MOVRAX,U64 0x10[RSP]\n"
"MOVRAX,U64 0x100[RSP]\n"
"MOVRAX,U64 [RAX]\n"
"MOVRAX,U64 0x10[RAX]\n"
"MOVRAX,U64 0x100[RAX]\n"
"MOVRAX,U64 [R8*8]\n"
"MOVRAX,U64 0x10[R8*8]\n"
"MOVRAX,U64 0x100[R8*8]\n"
"MOVRAX,U64 [0x1122]\n"
"};;",
    CCF_DONT_FREE_BUF,
    "TEST.HC"
  );
  Lex(cctrl);
  blob=PrsAsmBlk(cctrl);
  oret=ret=blob->data;
  JITFixupAiwniosAOTBlob(cctrl,blob,ret);
  CmpCtrlDel(cctrl);
  while(ret<oret+blob->len)
    ret=DisasOpc(DocPut,ret);
  AiwniosAOTBlobDel(blob);
  return oret;
}
//AsmTest;
