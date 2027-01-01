#include "air/isa_features.h"
#include "cir.h"
#include "../sanitize_contract.h"
#include "air/pgo.h"
#include "cir_llvm.h"
#include "static_image.h"
#include "../debug_flags.h"
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

extern void fe_diagnostics(bool quiet,bool werror);

#include "cir_private_copy.inc"
#include "bit_intrinsics.h"
#include "cir_popcount_loop.inc"
#include "../driver_options.h"
#ifndef AIRC23_FE_EMBEDDED_MAIN
#include "../../src/abi_profile.c"
#endif

#define CHECK_ARCH(arch, ...) _Static_assert((int)FE_TARGET_##arch == (int)AIR_ARCH_##arch, "target ABI mismatch");
C23_TARGETS(CHECK_ARCH)
#undef CHECK_ARCH

static const CirTarget cir_targets[] = {
#define TARGET(arch, ...) [FE_TARGET_##arch] = CIR_TARGET_##arch,
  C23_TARGETS(TARGET)
#undef TARGET
};

static const char *argument(int argc,char **argv,int *i) {
  if (*i+1 == argc) fe_error((SrcLoc){0},"%s needs an argument",argv[*i]);
  return argv[++*i];
}

/* The enabled set is downward closed. Enabling a child grants its
   predecessors; disabling a prerequisite removes every dependent child. */
static int xf_index(const char*a){
  const char *name=!strncmp(a,"-mno-",5)?a+5:!strncmp(a,"-m",2)?a+2:"";
  return fe_xf_index(name,strlen(name));
}
/* Record explicit selection separately from the fallback tier so -O flags
   and selector overrides are order-independent; last selector override wins. */
static bool x64_selector_option(const char *arg,unsigned *enabled,unsigned *disabled) {
  bool off=!strncmp(arg,"--no-air-x64-",13);
  if(!off && strncmp(arg,"--air-x64-",10)) return false;
  const char *name=arg+(off?13:10);
#define SELECT(suffix, flag) !strcmp(name,suffix) ? flag :
  unsigned bit=C23_X64_SELECTORS(SELECT) 0;
#undef SELECT
  if(!bit)return false;
  if(off) { *disabled|=bit; *enabled&=~bit; }
  else { *enabled|=bit; *disabled&=~bit; }
  return true;
}

static bool pref(const char *s,const char *p) { return !strncmp(s,p,strlen(p)); }

static int llvm_inline_attr_order(const void *a,const void *b){
  return strcmp(((const CirLLVMInlineAttr *)a)->name,((const CirLLVMInlineAttr *)b)->name);
}
static unsigned llvm_inline_attr_policy(const Var *v){
  const FeAttrs *a=fe_var_attrs(v);
  return !a?0:(a->always_inline?CIR_LLVM_INLINE_ALWAYS:0)|
              (a->noinline?CIR_LLVM_INLINE_NEVER:0);
}
static void llvm_collect_inline_attrs(CirModule *m,const Var *program){
  size_t n=0,marked=0;
  for(const Var *v=program;v;v=v->next)if(v->kind==V_FUNCTION&&v->name){
    unsigned policy=llvm_inline_attr_policy(v);
    if(policy==(CIR_LLVM_INLINE_ALWAYS|CIR_LLVM_INLINE_NEVER))
      fe_error(v->loc,"AIR LLVM: conflicting always_inline/noinline attributes: %s",v->name);
    ++n;marked+=policy!=0;
  }
  if(!marked)return;
  if(n>SIZE_MAX/sizeof(CirLLVMInlineAttr))
    fe_error((SrcLoc){0},"AIR LLVM: too many function attributes");
  CirLLVMInlineAttr *attrs=fe_alloc(n*sizeof(*attrs));size_t j=0;
  for(const Var *v=program;v;v=v->next)if(v->kind==V_FUNCTION&&v->name)
    attrs[j++]=(CirLLVMInlineAttr){fe_var_asm_name(v)?fe_var_asm_name(v):v->name,llvm_inline_attr_policy(v)};
  qsort(attrs,n,sizeof(*attrs),llvm_inline_attr_order);
  size_t kept=0;
  for(size_t k=0;k<n;){
    const CirLLVMInlineAttr a=attrs[k++];
    while(k<n&&!strcmp(a.name,attrs[k].name)){
      /* Distinct source declarations sharing one assembler spelling are not
         allowed to silently strengthen/erase each other's inlining policy. */
      if(a.policy!=attrs[k].policy)
        fe_error((SrcLoc){0},"AIR LLVM: inconsistent inlining policy for source symbol %s",a.name);
      ++k;
    }
    if(a.policy)attrs[kept++]=a;
  }
  m->llvm_inline_attrs=attrs;m->llvm_ninline_attrs=kept;
}

static void parse_gnuc_version(FeOptions *o, const char *s) {
  unsigned v[3] = {0, 0, 0};
  for (unsigned i = 0;; ++i) {
    unsigned digits = 0;
    while (*s >= '0' && *s <= '9' && digits < 3) {
      v[i] = v[i] * 10 + (unsigned)(*s++ - '0');
      ++digits;
    }
    if (!digits || (*s && (*s != '.' || i == 2)))
      fe_error((SrcLoc){0}, "-fgnuc-version expects MAJOR[.MINOR[.PATCH]]");
    if (!*s) break;
    ++s;
  }
  o->gnuc_custom = true;
  for (unsigned i = 0; i < 3; ++i) o->gnuc_version[i] = v[i];
}

static void finish(FILE *f) {
  if ((f==stdout ? fflush(f) : fclose(f))) fe_error((SrcLoc){0},"output write failed");
}

static void make_quote(FILE *f,const char *p) {
  for (;*p;++p) {
    if (*p==' ' || *p=='\t' || *p=='#' || *p=='\\') fputc('\\',f);
    if (*p=='$') fputc('$',f);
    fputc(*p,f);
  }
}

static bool dir_prefix(const char *s,const char *dir) {
  size_t len=strlen(dir);
  return len && !strncmp(s,dir,len) && (dir[len-1]=='/' || s[len]=='/');
}

/* Parse unsigned decimal and saturate at the layout experiment's 64-byte
 * maximum. Validate the entire spelling even after saturation. */
static unsigned icache_bytes(const char *arg) {
  const char *v=strchr(arg,'=')+1;
  if(!*v)fe_error((SrcLoc){0},"invalid I-cache byte count: %s",arg);
  unsigned n=0;
  for(;*v;v++){
    if(*v<'0'||*v>'9')fe_error((SrcLoc){0},"invalid I-cache byte count: %s",arg);
    if(n<64){n=n*10+(unsigned)(*v-'0');if(n>64)n=64;}
  }
  return n;
}

/* Only explicit CLI and tier policy select native C features. The old
 * activation variables are compatibility inputs for unmarked library
 * producers, not inputs to a newly resolved C compiler invocation. */
static bool native_cross_option(int cli,bool aggressive) {
  return cli>=0 ? cli!=0 : aggressive;
}

#ifdef AIRC23_FE_EMBEDDED_MAIN
int airc23_fe_main(int argc,char **argv) {
#else
int main(int argc,char **argv) {
#endif
  FeOptions o={.c23=true,.gnu=true,.hosted=true};
  FeVisibility default_visibility=FE_VIS_DEFAULT;
  const char *in=NULL,*out="-",*depout=NULL,*target=NULL,*ignored_debug=NULL;
  const char *airbc_entry=NULL;
  bool emit_llvm_ir=false,emit_air_bc=false,write_pch=false;
  unsigned sanitize=0,sanitize_recover=0;bool sanitize_scope=false;
  bool end=false,preprocess=false,syntax=false,dep=false,dep_only=false,no_system=false,phony=false;
  bool standard_dirs=true,asm_source_lines=false,no_line_markers=false;
  int signed_char_opt=0;
  bool explicit_long_double=false,explicit_x64_isa=false,explicit_mabi=false;
  bool explicit_target_isa=false; /* any -m ISA/feature selection */
  bool signaling_nans=false,optimize_switches=false,exceptions=false;
  bool unroll_jam=false;
  bool private_copy_loop=false,sroa_snapshot=false,private_scalar_snapshot=false;
  int direct_risc_frame_offsets=-1; /* aggressive C AOT only by default */
  int loop_idioms=-1; /* -1: default on where eligible; 0/1 explicit. */
  int frame_slp=0; /* Default on in optimizing native x64 AOT modes. */
  int loop_vectorize=-1; /* -1: default on for AOT -O2/-O3; 0/1 explicit. */
  int vector_ssa=-1; /* Default on only for explicit aggressive AOT; 0/1 override. */
  int cuda_coproc=0; /* Default disabled in aircc (--air-cuda-coproc enables). */
  bool direct_scalar=true;
  int large_dispatch_slots=0,direct_scalar_homes=0,x64_frame_chain=0;
  int direct_locals=-1; /* Read-only entry locals: explicit aggressive default. */
  const char *march=NULL;
  int bmi_explicit=0, bmi2_explicit=0;
  uint32_t xf_on=0, xf_off=0;
  int aes_explicit=0, pclmul_explicit=0, crc32_explicit=0;
  int inline_small=-1;
  int rotate_idioms=-1;
  bool record_select_inline=true,private_record_copy=true,bitfield_span_loads=true;
  bool dead_entry_homes=true,sroa_small_partitions=true;
  bool source_heat_hints=true,large_dispatch_leaves=true,logical_value_chains=true;
  bool tail_handler_homes=true,tail_framed_locals=true,tail_once_blocks=true,tail_word_forward=true;
  bool lowbits_operands=true;
  int inline_branchy=-1,inline_proven_callbacks=-1;
  int inline_residency=-1;
  int vplan_early_canonicalize=-1,vplan_paired_reduce=-1,distinct_unreachable=-1;
  bool fixed_memory_builtins=false,freestanding_memory=false;
  bool executable_bindings=false;
  bool debug=false,dump_cir=false, emit_air_obj=false, emit_wasm=false, kernel=false, pic=true, pie=false, conserve_stack=false, peel_loops=false, trace_tails=false;
  int unroll_loops=-1; /* -1 default: bounded unroll from -O1. */
  int slp=-1; /* -1 default: guarded SLP from -O1 when the SLP lane is linked */
  bool retain_values=true,retain_exports=true;
  bool heavy=false; /* AOT heavy mode: Tier-3 bucket and aggressive caps */
  unsigned pic_level=0, opt_tier=0;
  int air_multi_address=0;
  int scalar_tbaa=-1; /* -1: default on at -O2+ (-fno-strict-aliasing disables). */
  int vector_aa=-1;   /* -1: default on at -O2+ (--no-air-vector-aa disables). */
  int shared_ssa=0,shared_licm=0,scoped_mem2reg=0,air_remat=0,air_cfg_thread=0,global_regalloc=0,air_strict_aliasing=0,air_skip_verify=-1;
  bool call_affinity=false;
  int var_home_reuse=0;
  unsigned select_enable=0, select_disable=0;
  int block_provenance=0; /* unset: dispatch and return-block pointers at -O3 */
  bool inner_mem2reg=false;
  bool graph_labels=false;
  int cross_ssa=-1,cross_alloc=-1,cross_simd=-1,cross_loop_loans=-1,cross_edge_transfers=-1,regional_split=-1;
  int x64_ra_policy=AIR_X64_RA_DEFAULT;
  bool inline_constant_dispatch=true;
  bool dominated_facts=false,sched_hazard_cert=true;
  int loop_forward=-1;
  bool icache_tuning=false;
  int air_icache_layout=0; /* Final unset/on/off selection. */
  int x64_scalar_fp_mem=-1;
  bool x64_zext32=true;
  bool ssa_fp_constants=false;
  bool compact_wide_div=true,abi_transfer=true;
  bool x64_void_return=true,x64_narrow_store_load=true,x64_bucket_layout=false;
  int graph_regalloc=-1; /* Tier default; explicit on/off overrides the final -O. */
  int air_cfg_cleanup=-1; /* Tier default; explicit on/off overrides the final -O. */
  int indirect_mem2reg=0, indirect_ssa=0, label_sched=0, label_combine=0, indirect_sccp=0, indirect_gvn=0;
  bool schedule_set=false;
  bool kernel_stack8=false,no_red_zone=false,prune_orphan_statics=false;
  CirOptions cir_options={.warn_frame_gt=UINT32_MAX}; /* UINT32_MAX: disabled */
#if defined(AIR_ENABLE_REFLECTION)
  const char *reflect_output=NULL;
#endif
  const char *standard="202311L";
  fe_strpush(&o.defines,"__AIRCC__=1");
  fe_strpush(&o.defines,"_AIRCC=1");
  for (int i=1;i<argc;++i) {
    const char *a=argv[i];
    if (end || a[0]!='-' || !a[1]) {
      if (in) fe_error((SrcLoc){0},"expected exactly one input translation unit");
      in=a; continue;
    }
    if (!strcmp(a,"--")) { end=true; continue; }
    int xb=xf_index(a);
    if(xb>=0){
      bool on=strncmp(a,"-mno-",5)!=0;
      /* Keep an enable and disable mask to apply to the selected -march
         base without consulting host capabilities for a named target. */
      xf_on=xf_set(xf_on,(unsigned)xb,on);
      if(on)xf_off&=~xf_set(0,(unsigned)xb,true);
      else xf_off|=~xf_set(~(uint32_t)0,(unsigned)xb,false);
      explicit_target_isa=explicit_x64_isa=true;
      if(on&&xb>FE_XF_SSE2){o.no_sse2=false;cir_options.no_sse=false;}
      if(on&&(xf_set(0,(unsigned)xb,true)&(1u<<FE_XF_AVX)))o.x64_no_avx=false;
      if(!on&&xb==FE_XF_AVX)o.x64_no_avx=true;
    }
    if (!strcmp(a,"--jit")) {
      o.jit=true;
    } else if (pref(a,"-std=")) {
      const char *s=a+5;
      if (!strcmp(s,"holyc")) {
        o.holyc=true;
        o.gnu=true;
        o.c23=true;
        o.c2y=false;
        standard="202311L";
        fe_strpush(&o.defines,"__HOLYC__=1");
        continue;
      }
      if (!strcmp(s,"iso9899:2024")) s="c23";
      if (!strcmp(s,"iso9899:1999")) s="c99";
      o.gnu=pref(s,"gnu"); s+=o.gnu?3:(*s=='c'?1:0);
      if (!strcmp(s,"2y")) standard="202500L";
      else if (!strcmp(s,"23") || !strcmp(s,"2x")) standard="202311L";
      else if (!strcmp(s,"17") || !strcmp(s,"18")) standard="201710L";
      else if (!strcmp(s,"11") || !strcmp(s,"1x")) standard="201112L";
      else if (!strcmp(s,"99") || !strcmp(s,"9x")) standard="199901L";
      else if (!strcmp(s,"89") || !strcmp(s,"90")) standard=NULL;
      else fe_error((SrcLoc){0},"unsupported dialect: %s",a);
      o.c2y=standard && !strcmp(standard,"202500L");
      o.c23=o.c2y || (standard && !strcmp(standard,"202311L"));
    } else if (pref(a,"-fgnuc-version=")) parse_gnuc_version(&o,a+15);
    else if (pref(a,"-fvisibility=")) {
      const char *mode=a+strlen("-fvisibility=");
      if(!strcmp(mode,"default"))default_visibility=FE_VIS_DEFAULT;
      else if(!strcmp(mode,"hidden"))default_visibility=FE_VIS_HIDDEN;
      else if(!strcmp(mode,"internal"))default_visibility=FE_VIS_INTERNAL;
      else if(!strcmp(mode,"protected"))default_visibility=FE_VIS_PROTECTED;
      else fe_error((SrcLoc){0},"invalid -fvisibility= mode '%s'",mode);
    }
    else if (!strcmp(a,"-o")) out=argument(argc,argv,&i);
    else if(!strcmp(a,"-g"))debug=true;
    else if(!strcmp(a,"-g0"))debug=false;
    else if(air_c23_ignored_debug_option(a)) {
      if(!ignored_debug)ignored_debug=a;
    } else if(!strcmp(a,"-fexceptions")||!strcmp(a,"-fno-exceptions"))
      exceptions=!strcmp(a,"-fexceptions");
    else if (!strcmp(a,"-E")) preprocess=true;
    else if (!strcmp(a,"--assembler-cpp")) {
      o.assembler_cpp=true;
      fe_strpush(&o.defines,"__ASSEMBLER__=1");
    }
    else if (!strcmp(a,"--assembler-i386")) o.assembler_i386=true;
    else if (!strcmp(a,"--assembler-tune-i386")) o.assembler_tune_i386=true;
    else if (!strcmp(a,"--assembler-source-lines")) asm_source_lines=true;
    else if (!strcmp(a,"-C")) o.keep_comments=true;
    else if (!strcmp(a,"-dM")) o.dump_macros=true;
    else if (!strcmp(a,"-fno-math-errno")) o.no_math_errno=true;
    else if (!strcmp(a,"-fmath-errno")) o.no_math_errno=false;
    else if (!strcmp(a,"-fasm")) o.asm_words=1;
    else if (!strcmp(a,"-fno-asm")) o.asm_words=-1;
    else if (!strcmp(a,"-fgnu89-inline")) o.gnu89_inline=1;
    else if (!strcmp(a,"-fno-gnu89-inline")) o.gnu89_inline=-1;
    else if (!strcmp(a,"-fshort-wchar")) o.short_wchar=true;
    else if (!strcmp(a,"-fno-short-wchar")) o.short_wchar=false;
    else if (!strcmp(a,"-fshort-enums")) o.short_enums=true;
    else if (!strcmp(a,"-fno-short-enums")) o.short_enums=false;
    else if (!strcmp(a,"-funsigned-bitfields") || !strcmp(a,"-fno-signed-bitfields")) o.unsigned_bitfields=true;
    else if (!strcmp(a,"-fsigned-bitfields") || !strcmp(a,"-fno-unsigned-bitfields")) o.unsigned_bitfields=false;
    else if (pref(a,"-mabi=")) {
      o.abi_spec=a+6;
      explicit_mabi=true;
    }
    else if (pref(a,"-mtls-model=")) {
      AirTlsModel tm;
      if (air_tls_model_parse(a+12,&tm)!=0)
        fe_error((SrcLoc){0},"invalid -mtls-model=: %s",a+12);
      o.tls_model_spec=a+12;
    }
    else if(!strcmp(a,"-mcrc32")||!strcmp(a,"-mno-crc32")){
      crc32_explicit=!strcmp(a,"-mcrc32")?1:-1;explicit_x64_isa=explicit_target_isa=true;
    }
    else if(!strcmp(a,"-maes")||!strcmp(a,"-mno-aes")||
            !strcmp(a,"-mpclmul")||!strcmp(a,"-mno-pclmul")){
      bool off=!strncmp(a,"-mno-",5);
      if(!strcmp(a+(off?5:2),"aes"))aes_explicit=off?-1:1;
      else pclmul_explicit=off?-1:1;
      explicit_x64_isa=explicit_target_isa=true;
    }
    else if(!strcmp(a,"-mbmi")||!strcmp(a,"-mno-bmi")||!strcmp(a,"-mbmi2")||!strcmp(a,"-mno-bmi2")){
      int value=!strncmp(a,"-mno-",5)?-1:1;
      if(a[strlen(a)-1]=='2')bmi2_explicit=value;
      else bmi_explicit=value;
      explicit_target_isa=explicit_x64_isa=true;
    }
    else if (!strcmp(a,"-mno-sse")) { cir_options.no_sse=true; explicit_target_isa=true; }
    else if (!strcmp(a,"-msse")) { cir_options.no_sse=false; explicit_target_isa=true; }
    else if (!strcmp(a,"-mno-sse2")) {
      /* SSE2 arithmetic is still required by the x86-64 SysV ABI (double
         arguments and returns), so this only drops the SSE2-level
         predefine and the passes that need full SSE2; it is not -mno-sse. */
      o.no_sse2=true; explicit_target_isa=true;
    }
    else if (!strcmp(a,"-msse2")) { cir_options.no_sse=false; o.no_sse2=false; explicit_target_isa=true; }
    else if(xb>=0) { /* recorded above */ }
    else if (!strcmp(a,"-mno-80387") || !strcmp(a,"-mno-fp-ret-in-387")) { cir_options.no_x87=true; explicit_target_isa=true; }
    else if (!strcmp(a,"-m80387") || !strcmp(a,"-mfp-ret-in-387")) { cir_options.no_x87=false; explicit_target_isa=true; }
    else if (!strcmp(a,"-mlong-double-64")) { o.long_double_64=true; explicit_long_double=true; }
    else if (!strcmp(a,"-mlong-double-80")) { o.long_double_64=false; explicit_long_double=true; }
    else if(!strcmp(a,"-mgeneral-regs-only")) { cir_options.no_sse=cir_options.no_x87=true; explicit_target_isa=true; }
    else if(!strcmp(a,"-mskip-rax-setup"))cir_options.skip_rax_setup=true;
    else if(!strcmp(a,"-mno-skip-rax-setup"))cir_options.skip_rax_setup=false;
    else if(!strcmp(a,"-mpreferred-stack-boundary=3"))kernel_stack8=true;
    else if(!strcmp(a,"-mno-red-zone"))no_red_zone=true;
    else if(!strcmp(a,"-mred-zone"))no_red_zone=false;
    else if(!strcmp(a,"-mno-mmx")||!strcmp(a,"-mmmx")||
            !strcmp(a,"-mno-3dnow")||!strcmp(a,"-m3dnow")) explicit_target_isa=true;
    else if(!strcmp(a,"-fno-instrument-functions")) {
      /* AIR never inserts implicit function entry/exit profiling hooks. */
    }
    else if(!strcmp(a,"-fasynchronous-unwind-tables"))cir_options.async_unwind=true;
    else if(!strcmp(a,"-fno-asynchronous-unwind-tables"))cir_options.async_unwind=false;
    else if(!strcmp(a,"-mtune=generic")||
            !strcmp(a,"-fno-unwind-tables")||!strcmp(a,"-fno-delete-null-pointer-checks")||
            !strcmp(a,"-fno-stack-check")) {
      /* Generic scheduling, no unwind/stack-check table instrumentation,
         and no pointer-null UB assumptions are baseline AIR invariants. */
    }
    else if(!strcmp(a,"-fno-strict-overflow")||!strcmp(a,"-fwrapv")) {
      /* Signed add/sub/mul/neg wrap modulo result width; suppress NSW. */
      cir_options.wrapv=true;
    }
    else if(!strcmp(a,"-fstrict-overflow")||!strcmp(a,"-fno-wrapv")) {
      cir_options.wrapv=false;
    }
    else if(!strcmp(a,"-fstrict-flex-arrays=3"))o.strict_flex_arrays=true;
    else if(!strcmp(a,"-fno-stack-clash-protection")) {
      /* Native x86-64 SysV stack allocations do not emit page probes. */
    }
    else if(!strcmp(a,"-fno-allow-store-data-races")) {
      /* Native C uses no CFG store speculation, and AIR scalar stores
         preserve their source widths. This is the default policy. */
    }
    else if(!strcmp(a,"-ftrivial-auto-var-init=zero"))o.auto_var_zero=true;
    else if(!strcmp(a,"-ftrivial-auto-var-init=uninitialized"))o.auto_var_zero=false;
    else if(!strcmp(a,"-funroll-loops"))unroll_loops=1;
    else if(!strcmp(a,"-fno-unroll-loops"))unroll_loops=0;
    else if(!strcmp(a,"-fslp-vectorize"))slp=1;
    else if(!strcmp(a,"-fno-slp-vectorize"))slp=0;
    else if(!strcmp(a,"--air-tier3")||!strcmp(a,"-O3-aggressive")){
      heavy=true;opt_tier=3;
    }
    else if(!strcmp(a,"-fpeel-loops"))peel_loops=true;
    else if(!strcmp(a,"-fno-peel-loops"))peel_loops=false;
    else if(!strcmp(a,"--optimize-switches"))optimize_switches=true;
    else if(!strcmp(a,"--air-sanitize-address"))sanitize|=AIR_SAN_ADDRESS;
    else if(!strcmp(a,"--air-sanitize-undefined"))sanitize|=AIR_SAN_UNDEFINED;
    else if(!strcmp(a,"--air-sanitize-scope"))sanitize_scope=true;
    else if(!strcmp(a,"--air-sanitize-recover-address"))sanitize_recover|=AIR_SAN_ADDRESS;
    else if(!strcmp(a,"--air-sanitize-recover-undefined"))sanitize_recover|=AIR_SAN_UNDEFINED;
    else if(!strncmp(a,"-march=",7)) {
      if(!a[7]) fe_error((SrcLoc){0},"-march= requires a CPU name");
      march=a+7; explicit_target_isa=true;
    }
    else if(!strcmp(a,"--forward-local-stores"))cir_options.forward_local_stores=true;
    else if(!strcmp(a,"--prefer-c-fallthrough"))cir_options.prefer_c_fallthrough=true;
#define TOGGLE(name, dest, off) \
    else if(!strcmp(a,"--air-" name)) dest=1; \
    else if(!strcmp(a,"--no-air-" name)) dest=off;
#define PAIR(name, field, dest, off) TOGGLE(name, dest, off)
#define ON(name, field) else if(!strcmp(a,"--air-" name)) cir_options.field=true;
    C23_FRONTEND_TOGGLES(TOGGLE)
    C23_DRIVER_OPTIONS(PAIR, ON)
#undef TOGGLE
#undef PAIR
#undef ON
    else if(pref(a,"--air-x64-ra-policy=")){
      x64_ra_policy=c23_x64_ra_policy(a+sizeof("--air-x64-ra-policy=")-1);
      if(x64_ra_policy<0)fe_error((SrcLoc){0},"--air-x64-ra-policy expects default, auction, leaf-linear or leaf-cheap");
    }
    else if(!strcmp(a,"--air-x64-leaf-linear"))x64_ra_policy=AIR_X64_RA_LEAF_LINEAR;
    else if(!strcmp(a,"--no-air-x64-leaf-linear"))x64_ra_policy=AIR_X64_RA_DEFAULT;
    else if(!strcmp(a,"--air-c-mem2reg"))cir_options.scalar_mem2reg=true;
    else if(!strcmp(a,"--no-air-c-mem2reg"))cir_options.scalar_mem2reg=false;
    else if(!strcmp(a,"--air-dom-gvn"))cir_options.dom_gvn=true;
    else if(!strcmp(a,"--air-simple-pre"))cir_options.simple_pre=true;
    else if(x64_selector_option(a,&select_enable,&select_disable)) { /* consumed */ }
    else if(pref(a,"--air-x64-icache-align=")){
      unsigned n=icache_bytes(a);
      cir_options.x64_icache_tuning.align_plus1=n<16?1:n==16?5:n<=32?6:7;
      icache_tuning=true;
    }
    else if(pref(a,"--air-x64-icache-pad=")){
      cir_options.x64_icache_tuning.pad=(uint8_t)icache_bytes(a);icache_tuning=true;
    }
    else if(!strcmp(a,"--air-icache-switch")){cir_options.x64_icache_switch=true;cir_options.x64_icache_switch_explicit_off=false;}
    else if(!strcmp(a,"--no-air-icache-switch")){cir_options.x64_icache_switch=false;cir_options.x64_icache_switch_explicit_off=true;}
    else if(!strcmp(a,"-fprofile-generate")||!strcmp(a,"--air-pgo-gen"))cir_options.pgo_gen_path="default.airpgo";
    else if(pref(a,"-fprofile-generate="))cir_options.pgo_gen_path=a+sizeof("-fprofile-generate=")-1;
    else if(pref(a,"--air-pgo-gen="))cir_options.pgo_gen_path=a+sizeof("--air-pgo-gen=")-1;
    else if(pref(a,"-fprofile-use="))cir_options.pgo_use_path=a+sizeof("-fprofile-use=")-1;
    else if(pref(a,"--air-pgo-use="))cir_options.pgo_use_path=a+sizeof("--air-pgo-use=")-1;
    else if(!strcmp(a,"-fstrict-aliasing"))scalar_tbaa=1;
    else if(!strcmp(a,"-fno-strict-aliasing"))scalar_tbaa=0;
    else if(!strcmp(a,"--air-skip-verify"))air_skip_verify=1;
    else if(!strcmp(a,"--no-air-skip-verify")||!strcmp(a,"--air-verify"))air_skip_verify=0;
    else if(!strcmp(a,"-O")||!strcmp(a,"-O1")){opt_tier=1;heavy=false;}
    else if(!strcmp(a,"-O2")){opt_tier=2;heavy=false;}
    else if(!strcmp(a,"-O3")){opt_tier=3;heavy=false;}
    else if(!strcmp(a,"-O0")||!strcmp(a,"-Og")||!strcmp(a,"-Os")||!strcmp(a,"-Oz")){opt_tier=0;heavy=false;}
    else if(!strcmp(a,"-ftracer"))trace_tails=true;
    else if(!strcmp(a,"-fno-tracer"))trace_tails=false;
    else if(!strcmp(a,"-fconserve-stack"))conserve_stack=true;
    else if(!strcmp(a,"--air-executable-bindings"))executable_bindings=true;
    else if(!strcmp(a,"-foptimize-sibling-calls"))cir_options.sibling_calls=true;
    else if(!strcmp(a,"-fno-optimize-sibling-calls"))cir_options.sibling_calls=false;
    else if(!strcmp(a,"-fverbose-asm"))cir_options.verbose_asm=true;
    else if(!strcmp(a,"-falign-jumps=1")||!strcmp(a,"-fno-align-jumps")||
            !strcmp(a,"-falign-loops=1")||!strcmp(a,"-fno-align-loops")||
            !strcmp(a,"-falign-labels=1")||!strcmp(a,"-fno-align-labels")) {
      /* AIR does not insert padding at jumps, loop headers, or labels.
         GCC n=1 also forbids padding; higher alignments are not supported. */
    }
    else if(!strcmp(a,"-falign-functions"))cir_options.fn_align_log2=5;
    else if(!strcmp(a,"-fno-align-functions"))cir_options.fn_align_log2=1;
    else if(pref(a,"-falign-functions=")||pref(a,"-fmin-function-alignment=")){
      char *end;const char *v=strchr(a,'=')+1;unsigned long n=strtoul(v,&end,10);
      if(end==v||*end||n>4096||(n&&(n&(n-1))))fe_error((SrcLoc){0},"function alignment must be a power of two from 1 to 4096");
      cir_options.fn_align_log2=1;for(;n>1;n>>=1)cir_options.fn_align_log2++;
    }
    else if(pref(a,"--air-fn-layout-align=")){
      char *end;const char *v=strchr(a,'=')+1;unsigned long n=strtoul(v,&end,10);
      if(end==v||*end||!n||n>4096||(n&(n-1)))
        fe_error((SrcLoc){0},"function layout alignment must be a power of two from 1 to 4096");
      cir_options.fn_layout_align_log2=1;for(;n>1;n>>=1)cir_options.fn_layout_align_log2++;
    }
    else if(pref(a,"--air-fn-layout-cold=")){
      char *end;const char *v=strchr(a,'=')+1;double n=strtod(v,&end);
      if(end==v||*end||!(n>=0.0&&n<=100.0))
        fe_error((SrcLoc){0},"function layout cold threshold must be a percentage from 0 to 100");
      cir_options.fn_layout_cold_percent=n;cir_options.fn_layout_cold_set=true;
    }
    else if(!strcmp(a,"-Wno-frame-larger-than"))
      cir_options.warn_frame_gt=UINT32_MAX; /* disabled */
    else if(pref(a,"-Wframe-larger-than=")){
      char *end;const char *v=strchr(a,'=')+1;unsigned long n=strtoul(v,&end,10);
      if(end==v||*end||n>0xffffffffUL)fe_error((SrcLoc){0},"invalid stack-frame warning threshold");
      /* Zero is a real threshold in GCC (warn for any non-empty frame);
         only UINT32_MAX means disabled. */
      cir_options.warn_frame_gt=(unsigned)n;
    }
    else if(!strcmp(a,"-fcf-protection=none")) {
      /* AIR's x86-64 backend does not instrument indirect branches or
         returns with CET, and does not advertise __CET__. */
    }
    else if (!strcmp(a,"-finline-small-functions")) inline_small=1;
    else if (!strcmp(a,"-fno-inline-small-functions")||!strcmp(a,"-fno-inline")) inline_small=0;
    else if (!strcmp(a,"--prune-orphan-statics")) prune_orphan_statics=true;
    else if (pref(a,"--air-reflection-output=")) {
#if defined(AIR_ENABLE_REFLECTION)
      const char *path=a+sizeof("--air-reflection-output=")-1;
      if(reflect_output||!*path||!strcmp(path,"-"))
        fe_error((SrcLoc){0},"invalid AIR reflection output path");
      reflect_output=path;
#else
      fe_error((SrcLoc){0},"AIR reflection requires a build with AIR_ENABLE_REFLECTION=ON");
#endif
    }
    else if (!strcmp(a,"--emit-cir")) { dump_cir=true; emit_air_obj=false; }
    else if (!strcmp(a,"--emit-llvm-ir")) emit_llvm_ir=true;
    else if (!strcmp(a,"--emit-air-bc")) emit_air_bc=true;
    else if (pref(a,"--airbc-entry=")) {
      const char *name=a+sizeof("--airbc-entry=")-1;
      if(airbc_entry||!*name)fe_error((SrcLoc){0},"--airbc-entry expects one nonempty function name");
      airbc_entry=name;
    }
    else if (!strcmp(a,"--emit-air-asm")) { dump_cir=false; emit_air_obj=false; emit_wasm=false; }
    else if (!strcmp(a,"--emit-air-obj")) { dump_cir=false; emit_air_obj=true; emit_wasm=false; }
    else if (!strcmp(a,"--emit-wasm-module")) { dump_cir=false; emit_air_obj=false; emit_wasm=true; cir_options.wasm_object=false; }
    else if (!strcmp(a,"--emit-wasm-object")) { dump_cir=false; emit_air_obj=false; emit_wasm=true; cir_options.wasm_object=true; }
    else if (pref(a,"--air-full-") || pref(a,"--air-thin-") || pref(a,"--air-lto-"))
      fe_error((SrcLoc){0},"native AIR LTO is not supported: %s",a);
    else if (!strcmp(a,"-fno-omit-frame-pointer")) cir_options.frame_pointer=true;
    else if (pref(a,"--air-schedule=")) {
      const char *mode=a+15;schedule_set=true;
      if (!strcmp(mode,"fast")) cir_options.schedule=CIR_SCHEDULE_FAST;
      else if (!strcmp(mode,"full")) cir_options.schedule=CIR_SCHEDULE_FULL;
      else if (!strcmp(mode,"egraph")) cir_options.schedule=CIR_SCHEDULE_EGRAPH;
      else fe_error((SrcLoc){0},"unknown AIR scheduler %s",mode);
    }
    else if (!strcmp(a,"-fsyntax-only")) syntax=true;
    else if (!strcmp(a,"-M") || !strcmp(a,"-MM") || !strcmp(a,"-MD") || !strcmp(a,"-MMD")) {
      dep=true; dep_only=!strcmp(a,"-M") || !strcmp(a,"-MM"); no_system=a[2]=='M';
    } else if (!strcmp(a,"-MF")) depout=argument(argc,argv,&i);
    else if (!strcmp(a,"-MT")) target=argument(argc,argv,&i);
    else if (!strcmp(a,"-MP")) phony=true;
    else if (!strcmp(a,"--air-write-pch")) write_pch=true;
    else if (!strcmp(a,"-include-pch")) {
      if(o.pch_load)fe_error((SrcLoc){0},"only one -include-pch is supported");
      o.pch_load=argument(argc,argv,&i);
    }
    else if (!strcmp(a,"-include")) fe_strpush(&o.forced_includes,argument(argc,argv,&i));
    else if (!strcmp(a,"-isystem")) fe_strpush(&o.system_dirs,argument(argc,argv,&i));
    else if (pref(a,"-iquote")) fe_strpush(&o.quote_dirs,a[7]?a+7:argument(argc,argv,&i));
    else if (pref(a,"-fmacro-prefix-map=")) {
      const char *map=a+sizeof("-fmacro-prefix-map=")-1;
      if (!strchr(map,'=')) fe_error((SrcLoc){0},"invalid -fmacro-prefix-map; expected OLD=NEW");
      fe_strpush(&o.macro_prefix_maps,map);
    }
    else if (!strcmp(a,"-nostdinc")) standard_dirs=false;
    else if (!strcmp(a,"-ffreestanding")) o.hosted=false;
    else if (!strcmp(a,"-fhosted")) o.hosted=true;
    else if (pref(a,"--target=") || !strcmp(a,"-target")) {
      const char *triple=pref(a,"--target=")?a+9:argument(argc,argv,&i);
      const C23Target *t=c23_target(triple);
      if (!t)
        fe_error((SrcLoc){0},"unsupported target triple: %s (supported: x86_64-unknown-linux-gnu, aarch64-linux-gnu, riscv64-linux-gnu, s390x-linux-gnu, e2k-linux-gnu, airbc, wasm32-wasi, wasm64-wasi)",triple);
      o.target=(FeTarget)t->arch;
      if(o.target!=FE_TARGET_AIRBC)cir_options.target=cir_targets[o.target];
    }
    else if (pref(a,"--sysroot=") || !strcmp(a,"--sysroot")) {
      o.sysroot=pref(a,"--sysroot=")?a+10:argument(argc,argv,&i);
    }
    else if (!strcmp(a,"--embed-dir") || !strcmp(a,"--embed-directory"))
      fe_strpush(&o.embed_dirs,argument(argc,argv,&i));
    else if (pref(a,"--embed-dir=") || pref(a,"--embed-directory="))
      fe_strpush(&o.embed_dirs,strchr(a,'=')+1);
    else if (!strcmp(a,"-w")) o.quiet=true;
    else if (!strcmp(a,"-Wno-pedantic")) {
      /* -pedantic-errors is the error form of the same group, so the
         negative switch must clear both (last switch wins). */
      o.warn_pedantic=false;
      o.pedantic_errors=false;
    }
    else if (!strcmp(a,"-Wc11-c23-compat") || !strcmp(a,"-Wc11-c2x-compat")) o.warn_c11_c23=1;
    else if (!strcmp(a,"-Wno-c11-c23-compat") || !strcmp(a,"-Wno-c11-c2x-compat")) o.warn_c11_c23=-1;
    else if (!strcmp(a,"-Wc23-c2y-compat")||!strcmp(a,"-Wpre-c2y-compat")) o.warn_c23_c2y=1;
    else if (!strcmp(a,"-Wno-c23-c2y-compat")||!strcmp(a,"-Wno-pre-c2y-compat")) o.warn_c23_c2y=-1;
    else if (!strcmp(a,"-Wwrite-strings")) o.write_strings=true;
    else if (!strcmp(a,"-Wno-write-strings")) o.write_strings=false;
    else if (!strcmp(a,"-Wvarargs")) o.no_warn_varargs=false;
    else if (!strcmp(a,"-Wno-varargs")) o.no_warn_varargs=true;
    else if (!strcmp(a,"-Woverflow")) o.no_warn_overflow=false;
    else if (!strcmp(a,"-Wno-overflow")) o.no_warn_overflow=true;
    else if (!strcmp(a,"-Wswitch-outside-range")) o.no_warn_switch_range=false;
    else if (!strcmp(a,"-Wno-switch-outside-range")) o.no_warn_switch_range=true;
    else if(!strcmp(a,"-Wall")||!strcmp(a,"-Wextra")||!strcmp(a,"-W")){
      if(!strcmp(a,"-Wall"))o.wall=true;else o.wextra=true;
      (void)fe_attr_option(&o,a);
    }
    else if(!strcmp(a,"--preprocessed-linemarkers"))o.preprocessed_linemarkers=true;
    else if(fe_attr_option(&o,a)) continue;
    else if(!strcmp(a,"-Wimplicit-function-declaration"))o.warn_implicit_function=1;
    else if(!strcmp(a,"-Wno-implicit-function-declaration"))o.warn_implicit_function=-1;
    else if(!strcmp(a,"-Werror=implicit-function-declaration")){o.warn_implicit_function=1;o.implicit_function_severity=1;}
    else if(!strcmp(a,"-Wno-error=implicit-function-declaration"))o.implicit_function_severity=-1;
    else if(!strcmp(a,"-Wimplicit-int"))o.warn_implicit_int=1;
    else if(!strcmp(a,"-Wno-implicit-int"))o.warn_implicit_int=-1;
    else if(!strcmp(a,"-Werror=implicit-int")){o.warn_implicit_int=1;o.implicit_int_severity=1;}
    else if(!strcmp(a,"-Wno-error=implicit-int"))o.implicit_int_severity=-1;
    else if(!strcmp(a,"-Wreturn-type"))o.warn_return_type=1;
    else if(!strcmp(a,"-Wno-return-type"))o.warn_return_type=-1;
    else if(!strcmp(a,"-Werror=return-type")){o.warn_return_type=1;o.return_type_severity=1;}
    else if(!strcmp(a,"-Wno-error=return-type"))o.return_type_severity=-1;
    else if(!strcmp(a,"-Wmissing-parameter-type"))o.warn_missing_param_type=1;
    else if(!strcmp(a,"-Wno-missing-parameter-type"))o.warn_missing_param_type=-1;
    else if(!strcmp(a,"-Werror=missing-parameter-type")){o.warn_missing_param_type=1;o.missing_param_type_severity=1;}
    else if(!strcmp(a,"-Wno-error=missing-parameter-type"))o.missing_param_type_severity=-1;
    else if(!strcmp(a,"-Wexpansion-to-defined"))o.warn_expansion_to_defined=1;
    else if(!strcmp(a,"-Wno-expansion-to-defined"))o.warn_expansion_to_defined=-1;
    else if(!strcmp(a,"-Werror=expansion-to-defined")){
      o.warn_expansion_to_defined=1;o.expansion_to_defined_severity=1;
    }
    else if(!strcmp(a,"-Wno-error=expansion-to-defined"))o.expansion_to_defined_severity=-1;
    else if(!strcmp(a,"-Wundef"))o.warn_undef=true;
    else if(!strcmp(a,"-Wno-undef"))o.warn_undef=false;
    else if(!strcmp(a,"-Werror=date-time"))o.error_date_time=true;
    else if(!strcmp(a,"-Wno-date-time")||!strcmp(a,"-Wno-error=date-time"))o.error_date_time=false;
    else if(!strcmp(a,"-Wfree-labels"))o.warn_free_labels=1;
    else if(!strcmp(a,"-Wno-free-labels"))o.warn_free_labels=-1;
    else if(!strcmp(a,"-Werror=free-labels")){o.warn_free_labels=1;o.free_label_severity=1;}
    else if(!strcmp(a,"-Wno-error=free-labels"))o.free_label_severity=-1;
    else if(!strcmp(a,"-Wstrict-prototypes"))o.warn_strict_prototypes=true;
    else if(!strcmp(a,"-Werror=strict-prototypes")){o.warn_strict_prototypes=true;o.strict_proto_severity=1;}
    else if(!strcmp(a,"-Wno-strict-prototypes"))o.warn_strict_prototypes=false;
    else if(!strcmp(a,"-Wno-error=strict-prototypes"))o.strict_proto_severity=-1;
    else if(!strcmp(a,"-Wold-style-definition"))o.warn_old_style_definition=1;
    else if(!strcmp(a,"-Wno-old-style-definition"))o.warn_old_style_definition=-1;
    else if(!strcmp(a,"-Werror=old-style-definition")){o.warn_old_style_definition=1;o.old_style_severity=1;}
    else if(!strcmp(a,"-Wno-error=old-style-definition"))o.old_style_severity=-1;
    else if(!strcmp(a,"-Wmissing-declarations"))o.warn_missing_declarations=true;
    else if(!strcmp(a,"-Wno-missing-declarations"))o.warn_missing_declarations=false;
    else if(!strcmp(a,"-Wmissing-prototypes"))o.warn_missing_prototypes=true;
    else if(!strcmp(a,"-Wno-missing-prototypes"))o.warn_missing_prototypes=false;
    else if(!strcmp(a,"-Wvla"))o.warn_vla=true;
    else if(!strcmp(a,"-Wno-vla"))o.warn_vla=false;
    else if(pref(a,"-Wno-")&&strcmp(a,"-Wno-error")) {
      /* Implicit declarations/types and invalid explicit returns are
         always diagnosed. Groups enable only implemented diagnostic kinds;
         a disabled kind never affects generated code. */
    }
    else if(!strcmp(a,"-fbuiltin"))o.no_builtin_alloca=false;
    else if(!strcmp(a,"-fno-builtin")||!strcmp(a,"-fno-builtin-alloca"))o.no_builtin_alloca=true;
    else if (!strcmp(a,"-fno-stack-protector")) {
      /* Baseline codegen has no implicit stack canary. */
    }
    else if (!strcmp(a,"-Werror")) o.werror=true;
    else if (!strcmp(a,"-Wno-error")) o.werror=false;
    else if (!strcmp(a,"-pedantic-errors")) o.pedantic_errors=true;
    else if (!strcmp(a,"-pedantic") || !strcmp(a,"-Wpedantic")) o.warn_pedantic=true;
    else if (!strcmp(a,"-fdiagnostics-plain-output")) {
      /* Diagnostics already have no carets, quoting, colors, or escapes. */
    }
    else if (!strcmp(a,"-fPIC") || !strcmp(a,"-fpic") || !strcmp(a,"-fPIE") || !strcmp(a,"-fpie")) {
      pic=true;pie=a[4]=='E'||a[4]=='e';pic_level=a[2]=='P'?2:1;
    } else if(!strcmp(a,"-fno-PIC")||!strcmp(a,"-fno-pic")||!strcmp(a,"-fno-PIE")||!strcmp(a,"-fno-pie")) {
      pic=false;pie=false;pic_level=0;
    } else if(!strcmp(a,"-mcmodel=kernel"))kernel=true;
    else if(!strcmp(a,"-mcmodel=small"))kernel=false;
    else if (!strcmp(a,"-fcommon") || !strcmp(a,"-fno-common")) {
      /* Tentative storage is always defined by this frontend and CIR has no
         common-symbol linkage, so both spellings are accepted as no-ops. */
    }
    else if (!strcmp(a,"-ffunction-sections") || !strcmp(a,"-fno-function-sections"))
      cir_options.function_sections=!strcmp(a,"-ffunction-sections");
    else if (!strcmp(a,"-fdata-sections") || !strcmp(a,"-fno-data-sections"))
      cir_options.data_sections=!strcmp(a,"-fdata-sections");
    /* Native x86 floating instructions preserve signaling exceptions; AIR
       does not use a fast-math mode that assumes signaling NaNs impossible. */
    else if (pref(a,"-ffp-contract=")) {
      const char *mode=a+strlen("-ffp-contract=");
      if(!strcmp(mode,"on"))o.fp_contract=true;
      else if(!strcmp(mode,"off"))o.fp_contract=false;
      else fe_error((SrcLoc){0},"unsupported -ffp-contract mode '%s' (use on or off)",mode);
    }
    else if (!strcmp(a,"-fno-trapping-math"))cir_options.fp_no_traps=true;
    else if (!strcmp(a,"-ftrapping-math"))cir_options.fp_no_traps=false;
    else if (!strcmp(a,"-fsignaling-nans")) signaling_nans=true;
    else if (!strcmp(a,"-fno-signaling-nans")) signaling_nans=false;
    else if (!strcmp(a,"-fsigned-char")) signed_char_opt=1;
    else if (!strcmp(a,"-funsigned-char")) signed_char_opt=-1;
    else if (!strcmp(a,"-P")) no_line_markers=true;
    else if (pref(a,"-I")) fe_strpush(&o.include_dirs,a[2]?a+2:argument(argc,argv,&i));
    else if (pref(a,"-D") || pref(a,"-U")) {
      /* Keep user operations in command-line order, after target predefines. */
      fe_strpush(&o.cli_macros,a[1]=='D'?"D":"U");
      fe_strpush(&o.cli_macros,a[2]?a+2:argument(argc,argv,&i));
    }
    else fe_error((SrcLoc){0},"unsupported frontend option: %s",a);
  }
  if(exceptions)fe_error((SrcLoc){0},"exception handling is unsupported: -fexceptions");
  air_c23_warn_debug_options("airc23-fe",ignored_debug);
  /* Computed-goto mem2reg is guarded by the private/address-not-taken scan
     and the must-def closure over every indirect source. On by default at
     -O2; the explicit flag still wins in both directions. */
  cir_options.source_heat_hints=source_heat_hints&&opt_tier>=1&&!kernel;
  cir_options.indirect_mem2reg=indirect_mem2reg>0||(indirect_mem2reg==0&&opt_tier>=2);
  cir_options.indirect_ssa=opt_tier>=2&&indirect_ssa>0;
  cir_options.label_sched=opt_tier>=2&&label_sched>0;
  cir_options.label_combine=opt_tier>=2&&label_combine>0;
  cir_options.indirect_sccp=opt_tier>=2&&indirect_sccp>0;
  cir_options.indirect_gvn=opt_tier>=2&&indirect_gvn>0;
  cir_options.scalar_mem2reg &= opt_tier>=2;
  /* Tier-2+ defaults: bounded known-trip unroll and guarded SLP.
     An explicit -f(no-)unroll-loops / -f(no-)slp-vectorize wins; otherwise
     both are selected from -O2 upward. SLP stays a no-op until a client
     supplies a typed-CIR provenance certificate. */
  cir_options.air_unroll=(unroll_loops>0||(unroll_loops<0&&(opt_tier>=2||heavy)))&&
    !kernel&&!cir_options.async_unwind;
  cir_options.slp=(slp>0||(slp<0&&(opt_tier>=2||heavy)))&&!kernel;
  cir_options.heavy=(heavy||opt_tier>=3)&&!kernel;
  cir_options.aggressive_aot=heavy&&!kernel;
  cir_options.no_retain_values=!retain_values;
  cir_options.no_retain_exports=!retain_exports;
  air_features_set(&cir_options.features,AIR_OPT_FEATURE_RETAINED_PRIVATE,
    cir_options.aggressive_aot&&retain_values);
  air_features_set(&cir_options.features,AIR_OPT_FEATURE_IMMUTABLE_EXPORTS,
    cir_options.aggressive_aot&&retain_exports);
  /* Enable scoped_mem2reg from -O1 so -O1 promotes locals out of the stack
     (beating tcc at runtime) while skipping heavier -O2/-O3 passes. */
  cir_options.lowbits_operands=opt_tier>=2&&lowbits_operands;
  cir_options.lowbits_guard_loops=loop_vectorize!=0;
  cir_options.rotate_idioms=opt_tier>=2&&rotate_idioms>0;
  cir_options.scoped_mem2reg=opt_tier>=1 &&
    (scoped_mem2reg>0 || (!scoped_mem2reg && !cir_options.scalar_mem2reg));
  if(shared_ssa>0&&!opt_tier)
    fe_error((SrcLoc){0},"--air-global-ssa requires -O1, -O2 or -O3");
  if(shared_licm>0&&opt_tier<2)
    fe_error((SrcLoc){0},"--air-licm requires -O2 or -O3");
  /* Native-only policy. The emitter still certifies each C function. */
  cir_options.frame_slp=!cir_options.no_sse && !o.no_sse2 &&
    (frame_slp>0 || (!frame_slp && opt_tier>=2));
  /* Ordinary -O1 stays lean. Its explicit SSA switch still means the
     bounded leaf-only contract rather than a silently ignored request. */
  cir_options.shared_ssa=shared_ssa>=0 && (opt_tier>=2 || (opt_tier==1&&shared_ssa>0));
  cir_options.leaf_ssa=opt_tier==1;
  cir_options.shared_licm=opt_tier>=2&&shared_licm>=0;
  cir_options.cross_licm_o3=opt_tier>=3&&shared_licm>=0&&!kernel&&!o.jit;
  cir_options.call_affinity=call_affinity;
  cir_options.cuda_coproc=(int8_t)(cuda_coproc>0?1:(cuda_coproc<0?-1:0));
  bool is_native_air=!emit_llvm_ir&&!emit_air_bc&&o.target!=FE_TARGET_AIRBC;
  o.distinct_unreachable=distinct_unreachable>0||
    (distinct_unreachable<0&&(is_native_air||emit_llvm_ir));
  cir_options.block_provenance=opt_tier>=2 && block_provenance>0
    ? CIR_HOME_BLOCK_ALL : (opt_tier>=2 && !block_provenance
    ? CIR_HOME_BLOCK_DISPATCH : CIR_HOME_BLOCK_OFF);
  cir_options.vplan_early_canonicalize=vplan_early_canonicalize>0||
    (vplan_early_canonicalize<0&&opt_tier>=2&&is_native_air);
  cir_options.vplan_paired_reduce=vplan_paired_reduce>0||
    (vplan_paired_reduce<0&&opt_tier>=2&&is_native_air);
  cir_options.var_home_reuse=var_home_reuse>0?1:
      var_home_reuse==0&&opt_tier>=2&&cir_options.scoped_mem2reg?2:0;
  cir_options.dispatch_homes &= opt_tier>=2 && cir_options.scoped_mem2reg&&block_provenance>=0&&var_home_reuse>=0;
  cir_options.inner_mem2reg=inner_mem2reg&&opt_tier>=2;
  cir_options.graph_labels=graph_labels;
  cir_options.graph_regalloc=graph_regalloc<0 ? opt_tier==3 : graph_regalloc!=0;
  cir_options.air_cfg_cleanup=air_cfg_cleanup<0 ? opt_tier>=2 : air_cfg_cleanup!=0;
  if((cir_options.dom_gvn||cir_options.simple_pre)&&opt_tier<2)
    fe_error((SrcLoc){0},"--air-dom-gvn and --air-simple-pre require -O2 or -O3");
  /* O3 enables the global allocator by default; an explicit flag wins.
     O2 and below keep the classic allocator, so their output is unchanged. */
  cir_options.global_regalloc=global_regalloc>0 ||
    (global_regalloc==0 && opt_tier>=3);
  if(!schedule_set)cir_options.schedule=opt_tier>=2?CIR_SCHEDULE_EGRAPH:CIR_SCHEDULE_FAST;
  /* Tier 2+ gets the bounded allocator extras by default; -O1 stays lean
     (scoped_mem2reg + direct local codegen) for fast compiles. */
  int allocator_tier=opt_tier>=2||cir_options.schedule>=CIR_SCHEDULE_EGRAPH;
  cir_options.air_multi_address=air_multi_address>0||(air_multi_address==0&&allocator_tier);
  cir_options.air_remat=air_remat>0||(air_remat==0&&allocator_tier);
  cir_options.air_cfg_thread=air_cfg_thread>0||(air_cfg_thread==0&&allocator_tier);
  /* Proven frame-range / exact-address / C-restrict alias facts and same-block
   * RLE + store-to-load forwarding (no TBAA). Default on from -O2; explicit
   * --no-air-strict-aliasing still disables it. */
  cir_options.air_strict_aliasing=air_strict_aliasing>0||
    (air_strict_aliasing==0&&opt_tier>=2);
  /* Skip redundant internal air_valid()/cir_verify_function() re-checks on
   * trusted frontend output by default; --air-verify re-enables full checks. */
  cir_options.air_skip_verify=air_skip_verify!=0;
  o.no_sse=cir_options.no_sse;
  if(o.long_double_64)cir_options.no_x87=true;
  if(kernel&&pic)fe_error((SrcLoc){0},"kernel code model does not support PIC or PIE");
  if(kernel_stack8&&(!kernel||!no_red_zone||!cir_options.no_sse||!cir_options.no_x87))
    fe_error((SrcLoc){0},"8-byte incoming stack requires kernel code model, no red zone, no SSE and no x87");
  cir_options.kernel_stack8=kernel_stack8;
  if(cir_options.skip_rax_setup&&!cir_options.no_sse)
    fe_error((SrcLoc){0},"-mskip-rax-setup requires SSE disabled");
  cir_options.code_model=kernel?CIR_ABSOLUTE_KERNEL:pic?CIR_PIC:CIR_ABSOLUTE_SMALL;
  if(pic_level) {
    fe_strpush(&o.defines,pic_level==2?"__PIC__=2":"__PIC__=1");
    fe_strpush(&o.defines,pic_level==2?"__pic__=2":"__pic__=1");
    if(pie){
      fe_strpush(&o.defines,pic_level==2?"__PIE__=2":"__PIE__=1");
      fe_strpush(&o.defines,pic_level==2?"__pie__=2":"__pie__=1");
    }
  }
  fe_strpush(&o.defines,kernel?"__code_model_kernel__=1":"__code_model_small__=1");
  if (!in) fe_error((SrcLoc){0},"missing input translation unit");
#if !defined(__linux__) || !defined(__x86_64__) || defined(AIR_C23_WASI_HOST)
  if(emit_llvm_ir)fe_error((SrcLoc){0},"LLVM emission requires a Linux x86-64 host");
#endif
  if(emit_llvm_ir&&(o.holyc||o.jit||emit_air_obj||emit_wasm||o.tls_model_spec||
       cir_options.pgo_gen_path||cir_options.pgo_use_path||cir_options.opt_stats))
    fe_error((SrcLoc){0},"AIR LLVM requires hosted SysV C without native backend controls");
  if (o.abi_spec && !*o.abi_spec) fe_error((SrcLoc){0},"empty -mabi= value");
  if(emit_air_bc&&(o.target!=FE_TARGET_AIRBC||o.hosted||o.holyc||o.jit||
     o.assembler_cpp||preprocess||syntax||dep||dump_cir||emit_llvm_ir||emit_air_obj))
    fe_error((SrcLoc){0},"--emit-air-bc requires freestanding AIRBC C output");
  if(airbc_entry&&!emit_air_bc)fe_error((SrcLoc){0},"--airbc-entry requires AIRBC compilation");
  if(o.target==FE_TARGET_AIRBC&&!emit_air_bc&&!preprocess&&!syntax&&!dep_only&&!dump_cir)
    fe_error((SrcLoc){0},"AIRBC C code generation requires --emit-air-bc");
  if(default_visibility!=FE_VIS_DEFAULT&&!preprocess&&!syntax&&!dep_only&&
     (o.holyc||o.jit||o.target==FE_TARGET_AIRBC||o.target==FE_TARGET_WASM32||o.target==FE_TARGET_WASM64))
    fe_error((SrcLoc){0},"non-default -fvisibility= requires ELF C output");
  if (o.keep_comments && !preprocess) fe_error((SrcLoc){0},"-C requires -E");
  if (o.dump_macros && !preprocess) fe_error((SrcLoc){0},"-dM requires -E");
  fe_diagnostics(o.quiet,o.werror);
  if (standard) {
    char v[40];
    snprintf(v,sizeof v,"__STDC_VERSION__=%s",standard);
    fe_strpush(&o.defines,fe_copy(v,strlen(v)));
  }
  bool is_signed_char = signed_char_opt ? (signed_char_opt > 0) : (o.target == FE_TARGET_X86_64);
  o.plain_char_unsigned = !is_signed_char;
  if (!is_signed_char) fe_strpush(&o.defines,"__CHAR_UNSIGNED__=1");
  if (signaling_nans && !o.assembler_cpp) fe_strpush(&o.defines,"__SUPPORT_SNAN__=1");
  if (!o.gnu) fe_strpush(&o.defines,"__STRICT_ANSI__=1");
  if((o.assembler_i386||o.assembler_tune_i386||asm_source_lines)&&
      (!o.assembler_cpp||(!preprocess&&!dep_only)))
    fe_error((SrcLoc){0},"this target profile is only for assembler preprocessing");
  if(o.long_double_64&&o.assembler_i386)
    fe_error((SrcLoc){0},"-mlong-double-64 is only supported for the x86-64 ELF target");
  if(o.assembler_tune_i386&&!o.assembler_i386)
    fe_error((SrcLoc){0},"i386 tune requires the assembler i386 target profile");
  AirAbiProfile active_abi;
  char abi_err[128]={0};
  if (explicit_mabi && !*o.abi_spec) fe_error((SrcLoc){0},"empty -mabi= value");
  if (air_abi_profile_parse(o.abi_spec, (AirAbiArch)o.target, o.holyc?1:0,
                            &active_abi, abi_err, sizeof(abi_err)) != 0) {
    fe_error((SrcLoc){0},"invalid -mabi=: %s",abi_err[0]?abi_err:o.abi_spec);
  }
  if (explicit_mabi && o.target == FE_TARGET_X86_64 &&
      active_abi.preset != AIR_ABI_SYSV && active_abi.preset != AIR_ABI_MS)
    fe_error((SrcLoc){0},"-mabi= expects sysv or ms for x86-64 C");
  o.x64_default_ms_abi=active_abi.preset==AIR_ABI_MS;
  if(sanitize&&active_abi.preset!=AIR_ABI_SYSV)
    fe_error((SrcLoc){0},"native sanitizers currently require hosted x86-64 SysV C AOT");
  if(sanitize&AIR_SAN_ADDRESS)
    fe_strpush(&o.defines,"__SANITIZE_ADDRESS__=1");
  o.native_musttail=is_native_air&&!emit_wasm&&o.target==FE_TARGET_X86_64&&
    active_abi.preset==AIR_ABI_SYSV&&!explicit_mabi&&!o.assembler_i386&&
    !o.holyc&&!o.jit&&!kernel&&!cir_options.async_unwind&&
    !cir_options.pgo_gen_path&&!cir_options.pgo_use_path;
  if (o.tls_model_spec && air_tls_model_parse(o.tls_model_spec,&active_abi.tls_model)!=0) {
    fe_error((SrcLoc){0},"invalid -mtls-model=: %s",o.tls_model_spec);
  }
  if (o.target == FE_TARGET_X86_64 && !kernel && !o.jit) {
    if (active_abi.tls_model == AIR_TLS_LOCAL_EXEC)
      cir_options.tls_exec_mode = 2;
    else if (active_abi.tls_model == AIR_TLS_GLOBAL_EXEC)
      cir_options.tls_exec_mode = 0;
    else if (opt_tier >= 1 && (!pic || pie || pic_level == 0))
      cir_options.tls_exec_mode = 1;
  }
  air_abi_push_profile(&active_abi);
  /* One data model drives pointer types, long and the predefines: wasm32 is
     ILP32, every other target is LP64. */
  o.pointer_bits = o.target == FE_TARGET_WASM32 ? 32 : 64;
  fe_set_pointer_width(o.pointer_bits);
  fe_set_target(o.target);
  if (o.target != FE_TARGET_X86_64) {
    const char *tname=c23_targets[o.target].name;
    if (debug)
      fe_error((SrcLoc){0},"DWARF debug emission (-g) is not yet supported for %s",tname);
    if (emit_llvm_ir)
      fe_error((SrcLoc){0},"-emit-llvm is not supported for %s",tname);
    if ((explicit_mabi && active_abi.arch != (AirAbiArch)o.target) ||
        o.x64_default_ms_abi || explicit_long_double || explicit_x64_isa ||
        kernel || cir_options.async_unwind || o.assembler_i386 ||
        cir_options.skip_rax_setup || kernel_stack8)
      fe_error((SrcLoc){0},"x86-64-only ABI/ISA/unwind/code-model option is unsupported for %s",tname);
    o.no_sse=true;
    cir_options.no_sse=true;
    cir_options.no_x87=true;
    cir_options.shared_ssa=false;
    cir_options.shared_licm=false;
  }
  if (standard_dirs) {
    const char *bundled=getenv("AIRC23_INCLUDE");
    if (!o.assembler_i386&&bundled&&*bundled) fe_strpush(&o.system_dirs,bundled);
    if (o.target != FE_TARGET_X86_64) {
      const char *triple=c23_targets[o.target].triple;
      bool found_hosted_headers = false;
      if (o.sysroot && *o.sysroot) {
        if (access(o.sysroot, R_OK) != 0)
          fe_error((SrcLoc){0},"target sysroot does not exist: %s",o.sysroot);
        size_t n=strlen(o.sysroot)+strlen(triple)+48;
        const char *rels[3]={"/usr/include/%s","/usr/include","/include"};
        for (int ri=0;ri<3;++ri) {
          char *dir=fe_alloc(n);
          if (ri==0) snprintf(dir,n,"%s/usr/include/%s",o.sysroot,triple);
          else snprintf(dir,n,"%s%s",o.sysroot,rels[ri]);
          if (!access(dir,R_OK)) {
            fe_strpush(&o.system_dirs,dir);
            char *probe=fe_alloc(strlen(dir)+16);
            snprintf(probe,strlen(dir)+16,"%s/stdio.h",dir);
            if (!access(probe,R_OK)) found_hosted_headers=true;
            free(probe);
          }
        }
      } else {
        const char *fmts[3]={"/usr/%s/usr/include","/usr/%s/include","/usr/include/%s"};
        for (int ri=0;ri<3;++ri) {
          char buf[160], probe[192];
          snprintf(buf,sizeof buf,fmts[ri],triple);
          if (!access(buf,R_OK)) {
            fe_strpush(&o.system_dirs,fe_copy(buf,strlen(buf)));
            snprintf(probe,sizeof probe,"%s/stdio.h",buf);
            if (!access(probe,R_OK)) found_hosted_headers=true;
          }
        }
      }
      if (o.hosted && !found_hosted_headers)
        fe_error((SrcLoc){0},"hosted %s compilation requires a target sysroot with C headers (--sysroot=<path> or /usr/%s), or pass -ffreestanding",triple,triple);
    } else {
      const char *target_headers=o.assembler_i386?"/usr/include/i386-linux-gnu":"/usr/include/x86_64-linux-gnu";
      if(!access(target_headers,R_OK))fe_strpush(&o.system_dirs,target_headers);
      fe_strpush(&o.system_dirs,"/usr/local/include");
      fe_strpush(&o.system_dirs,"/usr/include");
    }
  }
#if defined(__linux__) && defined(__x86_64__)
  /* The LLVM emitter has no posit type/ABI contract. */
  o.posit_types=o.c23&&o.target==FE_TARGET_X86_64&&!o.assembler_cpp&&!o.x64_default_ms_abi&&!emit_llvm_ir&&!kernel;
#endif
  o.standard_year=standard?(unsigned)strtoul(standard,NULL,10)/100:1989;
  if(o.standard_year<1999&&o.gnu89_inline<0)fe_error((SrcLoc){0},"ISO inline rules require C99 or later");
  if(private_copy_loop&&(opt_tier<2||debug||kernel))
    fe_error((SrcLoc){0},"--air-c-private-copy-loop requires optimized source CIR without debug or kernel");
  {
    /* The experimental branch enables loop idioms by default, but only in a
       mode that can carry the AirFunction option. An explicit request in an
       unsupported mode is an error; the implicit default quietly disables. */
    bool eligible=!(opt_tier<1||debug||kernel||emit_llvm_ir);
    if(loop_idioms>0&&!eligible)
      fe_error((SrcLoc){0},"--air-loop-idioms requires native source AIR without debug or LTO");
    cir_options.loop_idioms=loop_idioms!=0&&eligible;
    /* Counted-loop vectorization is a throughput pass: on by default for
       AOT -O2/-O3, opt-out with --no-air-loop-vectorize. The JIT/Tier 1
       paths do not set AirFunction.loop_vectorize yet. */
    bool vector_eligible=!(opt_tier<2||debug||kernel||emit_llvm_ir);
    if(loop_vectorize>0&&!vector_eligible)
      fe_error((SrcLoc){0},"--air-loop-vectorize requires native source AIR without debug or LTO");
    cir_options.loop_vectorize=loop_vectorize!=0&&vector_eligible;
    cir_options.vector_ssa=vector_ssa>0 ||
      (vector_ssa<0&&cir_options.aggressive_aot&&vector_eligible&&o.target==FE_TARGET_X86_64);
    air_features_set(&cir_options.features,AIR_OPT_FEATURE_VECTOR_SSA,
      o.target==FE_TARGET_X86_64&&cir_options.vector_ssa);
  }
  {
    AirIsaFeatures isa={0};
    if(march) {
      unsigned cpu=air_cpu_features();
      if(o.target!=FE_TARGET_X86_64)
        fe_error((SrcLoc){0},"-march=%s requires an x86-64 target",march);
      if(!air_isa_features(march,cpu,&isa))
        fe_error((SrcLoc){0},"-march=%s is not supported by this target or CPU",march);
    }
    /* As in GCC and Clang, -march chooses a base independent of its position.
       Apply explicit feature switches to that base in command-line order. */
    uint32_t xf=1;
    if(isa.cpu&AIR_CPU_SSE4_1) xf=xf_set(xf,FE_XF_SSE4_1,true);
    if(isa.cpu&AIR_CPU_SSE4_2) xf=xf_set(xf,FE_XF_SSE4_2,true);
    if(isa.use_avx)xf=xf_set(xf,FE_XF_AVX,true);
    if(isa.cpu&AIR_CPU_AVX2)xf=xf_set(xf,FE_XF_AVX2,true);
    if(isa.cpu&AIR_CPU_AVX512F)xf=xf_set(xf,FE_XF_AVX512F,true);
    if(isa.cpu&AIR_CPU_AVX512VL)xf=xf_set(xf,FE_XF_AVX512VL,true);
    if(isa.cpu&AIR_CPU_AVX512BW)xf=xf_set(xf,FE_XF_AVX512BW,true);
    if(march&&(!strcmp(march,"skylake-avx512")||!strcmp(march,"x86-64-v4")))
      xf=xf_set(xf_set(xf,FE_XF_AVX512CD,true),FE_XF_AVX512DQ,true);
    if(isa.target_features&AIR_FEATURE_FMA3)xf=xf_set(xf,FE_XF_FMA,true);
    xf=(xf|xf_on)&~xf_off;
    if(cir_options.no_sse||o.no_sse2)xf=0;
    o.x64_subfeatures=xf;
    /* Use the same final dependency closure for predefines, intrinsic
       admission and machine selection. In particular -mfma -mno-avx
       must not re-enable hardware FMA in a later, separate pass. */
    isa.use_avx=!!(xf&(1u<<FE_XF_AVX));
    isa.target_features&=(uint16_t)~(AIR_FEATURE_AVX2|AIR_FEATURE_AVX512F|AIR_FEATURE_SSE4_1|AIR_FEATURE_FMA3);
    if(xf&(1u<<FE_XF_AVX2))isa.target_features|=AIR_FEATURE_AVX2;
    if(xf&(1u<<FE_XF_AVX512F))isa.target_features|=AIR_FEATURE_AVX512F;
    if(xf&(1u<<FE_XF_SSE4_1))isa.target_features|=AIR_FEATURE_SSE4_1;
    if(xf&(1u<<FE_XF_FMA))isa.target_features|=AIR_FEATURE_FMA3;
    if(bmi_explicit>0)isa.target_features|=AIR_FEATURE_BMI1;
    if(bmi2_explicit>0)isa.target_features|=AIR_FEATURE_BMI2;
    if(bmi_explicit<0)isa.target_features&=(uint16_t)~AIR_FEATURE_BMI1;
    if(bmi2_explicit<0)isa.target_features&=(uint16_t)~AIR_FEATURE_BMI2;
    if(!emit_llvm_ir){
      if(isa.target_features&AIR_FEATURE_FMA3)o.x64_isa|=FE_X64_FMA;
      if(isa.target_features&AIR_FEATURE_BMI1)o.x64_isa|=FE_X64_BMI;
      if(isa.target_features&AIR_FEATURE_BMI2)o.x64_isa|=FE_X64_BMI2;
    }
    /* Explicit feature switches override the architecture default in either
       order (GCC). Generic x86-64-v3/v4 do not promise either extension. */
    if(crc32_explicit>0||(!crc32_explicit&&(xf&(1u<<FE_XF_SSE4_2))))o.x64_isa|=FE_X64_CRC32;
    if(aes_explicit>0 || (!aes_explicit && (isa.cpu&AIR_CPU_AES)))o.x64_isa|=FE_X64_AES;
    if(pclmul_explicit>0 || (!pclmul_explicit && (isa.cpu&AIR_CPU_PCLMUL)))o.x64_isa|=FE_X64_PCLMUL;
    if(cir_options.no_sse||o.no_sse2)o.x64_isa&=~(unsigned)(FE_X64_AES|FE_X64_PCLMUL);
    cir_options.target_features=isa.target_features;
    cir_options.use_avx=isa.use_avx!=0;
    cir_options.march_explicit=true;
    o.march_avx=isa.use_avx!=0;
    o.march_avx2=(isa.target_features&AIR_FEATURE_AVX2)!=0;
    o.march_fma=(isa.target_features&AIR_FEATURE_FMA3)!=0;
    o.march_bmi=(isa.target_features&AIR_FEATURE_BMI1)!=0;
    o.march_bmi2=(isa.target_features&AIR_FEATURE_BMI2)!=0;
    o.march_avx512=(isa.target_features&AIR_FEATURE_AVX512F)!=0;
    if(march&&!preprocess) fprintf(stderr,"aircc: %s\n",air_isa_summary(march,&isa));
  }
  if(emit_llvm_ir&&(dep||preprocess||syntax||
       dump_cir||debug||kernel||o.assembler_cpp||o.x64_default_ms_abi||o.x64_isa||!o.hosted||
       o.long_double_64||!pic||pic_level||no_red_zone||cir_options.frame_pointer||
       signaling_nans||cir_options.no_sse||cir_options.no_x87||cir_options.skip_rax_setup||
       explicit_target_isa||o.no_sse2||
       cir_options.async_unwind||cir_options.function_sections||cir_options.data_sections||
       cir_options.fn_align_log2))
    fe_error((SrcLoc){0},"LLVM emission requires the default hosted x86-64 SysV backend policy");
  o.emit_pragmas=preprocess&&!dep_only&&!o.dump_macros&&!o.assembler_cpp;
  o.parse_target_pragmas=!preprocess&&!dep_only&&!o.assembler_cpp;
  if(o.fp_contract&&(signaling_nans||kernel||emit_llvm_ir||emit_air_bc||dump_cir||
     (o.target!=FE_TARGET_X86_64&&o.target!=FE_TARGET_AARCH64&&o.target!=FE_TARGET_RV64)))
    fe_error((SrcLoc){0},"-ffp-contract=on requires native x64/AArch64/RV64 without -fsignaling-nans");
  cir_options.fma_frame_slp=o.fp_contract&&cir_options.fp_no_traps;
  o.reject_fp_env_pragmas=emit_llvm_ir;
  o.llvm_inline_policies=emit_llvm_ir;
#if defined(AIR_ENABLE_REFLECTION)
  if(reflect_output) {
    if(o.target!=FE_TARGET_X86_64||o.holyc||o.jit||o.assembler_cpp||kernel||
       dep||preprocess||syntax||dump_cir||emit_llvm_ir||
       !strcmp(reflect_output,in)||!strcmp(reflect_output,out))
      fe_error((SrcLoc){0},"AIR reflection needs one native x86-64 C compilation with distinct outputs");
    fe_reflect_start();
  }
#endif
  /* Let fe_pp() read and immediately free the raw source buffer after lexing. */
  if(write_pch || o.pch_load){
    if(o.forced_includes.len || (write_pch && o.pch_load) || o.assembler_cpp || o.holyc ||
       (write_pch && (dep || !strcmp(out,"-") || !strcmp(in,"-"))) || o.parse_observe)
      fe_error((SrcLoc){0},"PCH needs one named C prefix, without other forced includes");
    if(write_pch)o.pch_save=out;
  }
  Tokens t=fe_pp(in,NULL,&o);
  if(write_pch)return fe_semantic_failed()?1:0;
  if (dep) {
    FILE *f=fe_open_output(depout ? depout : dep_only ? out : "-");
    fputs(target ? target : "input.o",f); fputc(':',f);
    if (strcmp(in,"-")) { fputc(' ',f); make_quote(f,in); }
    for (size_t i=0;i<o.dependencies.len;++i) {
      const char *p=o.dependencies.data[i];
      bool skip=!strcmp(in,p);
      for (size_t j=0;j<i;++j) if (!strcmp(o.dependencies.data[j],p)) skip=true;
      for (size_t j=0;no_system && j<o.system_dirs.len;++j) if (dir_prefix(p,o.system_dirs.data[j])) skip=true;
      if (!skip) { fputc(' ',f); make_quote(f,p); }
    }
    fputc('\n',f);
    if (phony) for (size_t i=0;i<o.dependencies.len;++i) {
      const char *p=o.dependencies.data[i];
      if (strcmp(p,in)) { make_quote(f,p); fputs(":\n",f); }
    }
    finish(f);
  }
  if (dep_only) return fe_semantic_failed() ? 1 : 0;
  if (preprocess) {
    FILE *f=fe_open_output(out);
    if (o.dump_macros) fe_dump_macros(f);
    else if(asm_source_lines&&!no_line_markers)fe_print_asm_debug_tokens(f,&t);
    else fe_print_tokens(f,&t);
    finish(f); return fe_semantic_failed() ? 1 : 0;
  }
  if(cir_options.vplan_paired_reduce&&(emit_llvm_ir||emit_air_bc))
    fe_error((SrcLoc){0},"--air-vplan-paired-reduce requires source-native AIR (no LLVM/AIRBC serialization)");
  if(o.distinct_unreachable&&emit_air_bc)
    fe_error((SrcLoc){0},"--air-distinct-unreachable requires source AIR (no AIRBC serialization)");
  if(syntax)o.unused_const=-1; /* GCC diagnoses unused file objects when emitting. */
  /* GNU may_alias is accepted but not retained by the current type parser.
     Until that metadata survives typedefs and qualifiers, conservatively
     disable source TBAA for a TU containing any expanded spelling. GNU
     symbol alias declarations likewise fall back to the unknown class.
     This intentionally accepts false positives (ordinary variable names). */
  bool tbaa_on=(scalar_tbaa>0||(scalar_tbaa<0&&opt_tier>=2));
  bool vec_aa_on=(vector_aa>0||(vector_aa<0&&opt_tier>=2));
  if(tbaa_on)
    for(size_t j=0;j<t.len;j++)if(t.data[j].kind==T_IDENT){
      const char *name=fe_spelling(t.data[j]);
      if(!strcmp(name,"may_alias")||!strcmp(name,"__may_alias__")||
         !strcmp(name,"alias")||!strcmp(name,"__alias__")){
        tbaa_on=false;break;
      }
    }
  Var *program=fe_parse(&t,&o);
  /* Release the flat PP token stream at the parse->CIR boundary; AST nodes
   * only reference spelling-arena strings and SrcLoc paths, never Tok slots. */
  free(t.data);
  t=(Tokens){0};
  if (fe_semantic_failed()) return 1;
  if (syntax) return 0;
  if(debug)cir_options.debug_input=in;
  fe_static_set_big_endian(o.target==FE_TARGET_S390X);
  CirModule module={.fp_contract=o.fp_contract&&!cir_options.no_sse&&o.target==FE_TARGET_X86_64,
                    .fp_contract_risc=o.fp_contract&&(o.target==FE_TARGET_AARCH64||o.target==FE_TARGET_RV64),
                    .fp_contract_private_array=o.fp_contract&&o.target==FE_TARGET_X86_64,
                    .fp_contract_vector=o.fp_contract&&cir_options.fp_no_traps&&o.target==FE_TARGET_X86_64&&
                      active_abi.preset==AIR_ABI_SYSV&&!o.x64_default_ms_abi&&!o.assembler_i386&&!o.holyc&&!o.jit&&!cir_options.no_sse,
                    .x64_vector_base=o.x64_subfeatures,.prune_orphan_statics=prune_orphan_statics,.optimize_switches=optimize_switches,.inline_small=!kernel&&(inline_small>=0?inline_small:opt_tier>=2),.inline_branchy=(inline_branchy>0||(inline_branchy<0&&opt_tier>=3))&&opt_tier>=3&&o.target==FE_TARGET_X86_64&&!kernel&&!cir_options.async_unwind,
                    .inline_proven_callbacks=(inline_proven_callbacks>0||(inline_proven_callbacks<0&&opt_tier>=2))&&opt_tier>=2&&o.target==FE_TARGET_X86_64&&
                      active_abi.preset==AIR_ABI_SYSV&&!o.x64_default_ms_abi&&!o.assembler_i386&&!o.holyc&&!o.jit&&
                      !kernel&&!emit_wasm&&!emit_air_bc&&!cir_options.async_unwind,
                    .kernel_image=kernel,.conserve_stack=conserve_stack,.unroll_loops=(unroll_loops>0||(unroll_loops<0&&opt_tier>=2))&&!kernel&&!cir_options.async_unwind,.unroll_max_trip=8,.unroll_budget=opt_tier>=2?2048:96,.peel_loops=peel_loops,.trace_tails=trace_tails};
  cir_options.vector_aa=vec_aa_on&&!o.assembler_i386&&
    !o.holyc&&!o.jit&&!kernel&&!emit_air_bc&&!emit_llvm_ir&&!emit_wasm&&!dump_cir;
  module.scalar_tbaa=tbaa_on&&cir_options.air_strict_aliasing&&
    !o.assembler_i386&&!o.holyc&&!o.jit&&!kernel&&
    !emit_air_bc&&!emit_wasm&&!dump_cir;
  if(cir_options.pgo_gen_path && cir_options.pgo_use_path)
    fe_error((SrcLoc){0},"cannot combine -fprofile-generate and -fprofile-use");
  {
    uint64_t pgo_cfg = ((uint64_t)o.target) | ((uint64_t)opt_tier << 8) |
      ((uint64_t)cir_options.code_model << 12) |
      ((uint64_t)(cir_options.loop_vectorize ? 1 : 0) << 16) |
      ((uint64_t)(cir_options.air_unroll ? 1 : 0) << 17) |
      ((uint64_t)(cir_options.slp ? 1 : 0) << 18) |
      ((uint64_t)(cir_options.scoped_mem2reg ? 1 : 0) << 19) |
      ((uint64_t)(cir_options.shared_ssa ? 1 : 0) << 20) |
      ((uint64_t)(cir_options.shared_licm ? 1 : 0) << 21) |
      ((uint64_t)(cir_options.air_strict_aliasing ? 1 : 0) << 22) |
      ((uint64_t)(cir_options.vector_aa ? 1 : 0) << 23) |
      ((uint64_t)(module.scalar_tbaa ? 1 : 0) << 24) |
      ((uint64_t)(cir_options.vplan_early_canonicalize ? 1 : 0) << 25) |
      ((uint64_t)(cir_options.vplan_paired_reduce ? 1 : 0) << 26) |
      ((uint64_t)(o.distinct_unreachable ? 1 : 0) << 27) |
      ((uint64_t)cir_options.target_features << 32);
    cir_options.pgo_build_id = air_pgo_build_id(pgo_cfg);
  }
  module.inline_residency=module.inline_proven_callbacks&&cir_options.scoped_mem2reg&&
    (inline_residency>0||(inline_residency<0&&opt_tier>=2));
  /* Keep the pre-existing explicit request independent of the O3 default.
     In particular, a user can still explicitly request the old layout on FAST. */
  cir_options.air_icache_layout=air_icache_layout>0;
  cir_options.x64_icache_layout_explicit_off=air_icache_layout<0;
  /* Only ordinary native C O3 uses the implicit layout policy. Other
     producers, lower tiers, and FAST keep their previous defaults. */
  if(o.target==FE_TARGET_X86_64 && active_abi.preset==AIR_ABI_SYSV &&
     !o.x64_default_ms_abi && !o.assembler_i386 && !o.holyc && !o.jit &&
     !emit_air_bc && !emit_llvm_ir && !emit_wasm && !kernel) {
    cir_options.x64_icache_layout_default=!air_icache_layout&&opt_tier>=3&&
      cir_options.schedule!=CIR_SCHEDULE_FAST&&!debug&&!cir_options.async_unwind&&
      !cir_options.pgo_gen_path&&!cir_options.pgo_use_path;
    cir_options.x64_icache_elf_entry=(cir_options.air_icache_layout||
      cir_options.x64_icache_layout_default)&&!debug&&!cir_options.async_unwind;
    unsigned defaults=0, built=0;
    /* Label-mask is an O3-only C AOT policy even if a lower tier asked to
       enable it. No debug/unwind emission: their label/PC maps stay unchanged. */
    if(opt_tier==3 && !debug && !cir_options.async_unwind) {
      defaults|=AIR_X64_SELECT_LABEL_MASK;
      built|=AIR_X64_SELECT_LABEL_MASK;
    }
    if (cir_options.aggressive_aot) {
      defaults |= AIR_X64_SELECT_PAIR_TILE | AIR_X64_SELECT_PAIR_KEEP_X;
      built |= AIR_X64_SELECT_PAIR_TILE | AIR_X64_SELECT_PAIR_KEEP_X;
    } else if (opt_tier==3 && !debug && !cir_options.async_unwind &&
               !cir_options.pgo_gen_path && !cir_options.pgo_use_path &&
               cir_options.schedule!=CIR_SCHEDULE_FAST && !module.lto) {
      /* Shape-certified outer tiling is an ordinary O3 native-C policy;
         no wider activation of the other aggressive-AOT selectors. */
      defaults|=AIR_X64_SELECT_PAIR_TILE;
      built|=AIR_X64_SELECT_PAIR_TILE;
    }
    cir_options.x64_select=(uint8_t)((defaults|select_enable)&~select_disable&built);
    if(opt_tier==3 && cir_options.graph_regalloc && cir_options.air_remat &&
       !(select_disable & AIR_X64_SELECT_GRAPH_LEAF_REMAT) && !debug && !cir_options.async_unwind)
      cir_options.x64_select |= AIR_X64_SELECT_GRAPH_LEAF_REMAT;
  }
  /* Explicit aggressive mode is the local `heavy` parser state, NOT
   * cir_options.heavy (ordinary -O3 also uses the existing heavy caps).
   * A marked native C policy ignores legacy activation environment, with
   * explicit CLI enabling/disabling individual features. */
  bool native_cross_x64=o.target==FE_TARGET_X86_64&&active_abi.preset==AIR_ABI_SYSV&&
                        !o.x64_default_ms_abi&&!o.assembler_i386;
  bool native_cross_a64=o.target==FE_TARGET_AARCH64&&active_abi.preset==AIR_ABI_AAPCS64;
  bool native_cross_c=is_native_air&&!emit_wasm&&!o.holyc&&!o.jit&&!kernel;
  cir_options.compact_wide_div=compact_wide_div&&opt_tier==3&&native_cross_c&&native_cross_x64&&
    !explicit_mabi&&!module.lto&&cir_options.schedule!=CIR_SCHEDULE_FAST&&
    !cir_options.pgo_gen_path&&!cir_options.pgo_use_path;
  /* A forced frame chain at -O2 still permits private locals and
     bounded dispatch inlining. Keep allocator and frame policy separate. */
  module.logical_value_chains=logical_value_chains&&opt_tier==3&&native_cross_c&&native_cross_x64&&
    !module.lto&&!emit_llvm_ir&&!emit_air_bc&&!dump_cir&&cir_options.schedule!=CIR_SCHEDULE_FAST&&
    !cir_options.pgo_gen_path&&!cir_options.pgo_use_path;
  air_features_set(&cir_options.features,AIR_OPT_FEATURE_C_RECORD_SELECT_INLINE,
    record_select_inline&&module.inline_small&&native_cross_x64&&native_cross_c&&
    opt_tier==3&&!debug&&!kernel&&!explicit_mabi&&!module.lto&&!emit_llvm_ir&&!emit_air_bc&&!dump_cir&&
    !cir_options.async_unwind&&cir_options.schedule!=CIR_SCHEDULE_FAST&&
    !cir_options.pgo_gen_path&&!cir_options.pgo_use_path);
  module.record_select_inline=air_features_test(&cir_options.features,AIR_OPT_FEATURE_C_RECORD_SELECT_INLINE);
  bool minmax_trial_ok=opt_tier==3&&native_cross_c&&native_cross_x64&&
    !debug&&!module.lto&&!emit_llvm_ir&&!emit_air_bc&&!dump_cir&&!cir_options.async_unwind&&
    !cir_options.pgo_gen_path&&!cir_options.pgo_use_path;
  air_features_set(&cir_options.features,AIR_OPT_FEATURE_C_PRIVATE_RECORD_COPY,
    private_record_copy&&module.inline_small&&native_cross_x64&&native_cross_c&&
    opt_tier==3&&!debug&&!kernel&&!explicit_mabi&&!module.lto&&!emit_llvm_ir&&!emit_air_bc&&!dump_cir&&
    !cir_options.async_unwind&&cir_options.schedule!=CIR_SCHEDULE_FAST&&
    !cir_options.pgo_gen_path&&!cir_options.pgo_use_path);
  module.bitfield_span_loads=bitfield_span_loads&&native_cross_x64&&native_cross_c&&
    opt_tier==3&&!debug&&!kernel&&!explicit_mabi&&!module.lto&&!emit_llvm_ir&&!emit_air_bc&&!dump_cir&&
    !cir_options.async_unwind&&cir_options.schedule!=CIR_SCHEDULE_FAST&&
    !cir_options.pgo_gen_path&&!cir_options.pgo_use_path;
  bool short_home_policy=native_cross_x64&&native_cross_c&&
    opt_tier==3&&!debug&&!kernel&&!explicit_mabi&&!module.lto&&!emit_llvm_ir&&!emit_air_bc&&!dump_cir&&
    !cir_options.async_unwind&&cir_options.schedule!=CIR_SCHEDULE_FAST&&
    !cir_options.pgo_gen_path&&!cir_options.pgo_use_path;
  module.dead_entry_homes=dead_entry_homes&&short_home_policy;
  module.sroa_small_partitions=sroa_small_partitions&&short_home_policy;
  module.minmax_select=minmax_trial_ok&&getenv("AIR_EXPERIMENTAL_C_MINMAX_SELECT");
  module.minmax_local_select=minmax_trial_ok&&getenv("AIR_EXPERIMENTAL_C_LOCAL_MINMAX_SELECT");
  bool tune_dispatch=opt_tier>=3||(opt_tier==2&&native_cross_x64&&cir_options.frame_pointer);
  cir_options.large_dispatch_leaves=large_dispatch_leaves&&module.inline_small&&tune_dispatch&&
    native_cross_c&&o.target==FE_TARGET_X86_64&&active_abi.preset==AIR_ABI_SYSV&&
    !o.x64_default_ms_abi&&!o.assembler_i386&&!emit_llvm_ir&&!module.lto&&
    cir_options.schedule!=CIR_SCHEDULE_FAST&&!cir_options.async_unwind&&
    !cir_options.pgo_gen_path&&!cir_options.pgo_use_path;
  cir_options.large_dispatch_slots=native_cross_c&&o.target==FE_TARGET_X86_64&&
    active_abi.preset==AIR_ABI_SYSV&&!o.x64_default_ms_abi&&!o.assembler_i386&&
    !cir_options.async_unwind&&!cir_options.pgo_gen_path&&!cir_options.pgo_use_path&&
    cir_options.scoped_mem2reg&&opt_tier>=2&&
    large_dispatch_slots>=0;
  if(cir_options.large_dispatch_slots&&large_dispatch_slots>0)cir_options.large_dispatch_slots=2;
  bool native_tail_tuning=o.native_musttail&&native_cross_c&&tune_dispatch&&!module.lto&&
    cir_options.schedule!=CIR_SCHEDULE_FAST&&!cir_options.async_unwind&&
    !cir_options.pgo_gen_path&&!cir_options.pgo_use_path;
  cir_options.tail_handler_homes=tail_handler_homes&&native_tail_tuning;
  cir_options.tail_framed_locals=tail_framed_locals&&native_tail_tuning;
  module.tail_once_blocks=tail_once_blocks&&native_tail_tuning;
  cir_options.tail_word_forward=tail_word_forward&&native_tail_tuning;
  cir_options.cross_snapshots&=native_cross_c&&(native_cross_x64||native_cross_a64);
  cir_options.cross_direct_exports&=native_cross_c&&native_cross_x64;
  if(x64_ra_policy==AIR_X64_RA_LEAF_CHEAP)
    fe_error((SrcLoc){0},"leaf-cheap is a native scalar JIT policy: use AirTierConfig.x64_ra_policy_tiers; C AOT supports leaf-linear or auction");
  if(x64_ra_policy!=AIR_X64_RA_DEFAULT&&(!native_cross_c||!native_cross_x64))
    fe_error((SrcLoc){0},"--air-x64-ra-policy requires native x64 C AOT; use AirTierConfig.x64_ra_policy_tiers for native JIT");
  if((o.holyc||o.jit)&&(cross_ssa>=0||cross_alloc>=0||cross_simd>=0||cross_loop_loans>=0||cross_edge_transfers>=0||regional_split>=0))
    fe_error((SrcLoc){0},"native cross feature switches require native C AOT, not JIT/HolyC");
  if((native_cross_x64||native_cross_a64)&&native_cross_c){
    bool aggressive=cir_options.aggressive_aot&&!debug&&!cir_options.async_unwind&&
                    !cir_options.pgo_gen_path&&!cir_options.pgo_use_path;
    bool fast_veto=cir_options.schedule==CIR_SCHEDULE_FAST&&graph_regalloc<=0&&global_regalloc<=0;
    bool cross_default=!fast_veto&&(aggressive||(native_cross_x64&&(opt_tier>=2||cir_options.graph_regalloc||cir_options.global_regalloc)));
    bool request_auction=native_cross_x64&&x64_ra_policy==AIR_X64_RA_AUCTION&&opt_tier>=2&&cross_ssa!=0&&cross_alloc!=0;
    bool cross_requested=native_cross_option(cross_ssa,cross_default||request_auction);
    bool alloc_requested=native_cross_option(cross_alloc,cross_default||request_auction);
    /* SSA-specific native transforms share the producer's parent policy.
     * This is a TU request, not a per-function allocation proof: small
     * loops can still use their certified local fallback. */
    bool native_ssa_policy=native_cross_x64&&cross_requested&&alloc_requested&&
                           cir_options.schedule!=CIR_SCHEDULE_FAST;
    bool loop_eligible=native_ssa_policy&&opt_tier==3&&!explicit_mabi&&!kernel&&
      !debug&&!cir_options.async_unwind&&!cir_options.pgo_gen_path&&!cir_options.pgo_use_path;
    air_features_set(&cir_options.features,AIR_OPT_FEATURE_LOOP_FORWARD,
      loop_eligible&&native_cross_option(loop_forward,aggressive));
    if(native_cross_x64)cir_options.cross_licm_o3&=native_ssa_policy;
    cir_options.features_valid=true;
    air_features_set(&cir_options.features,AIR_OPT_FEATURE_X64_ABI_TRANSFER,
        abi_transfer&&native_cross_x64&&native_cross_c&&opt_tier==3&&!explicit_mabi&&
        !module.lto&&!debug&&!cir_options.async_unwind&&cir_options.schedule!=CIR_SCHEDULE_FAST&&
        !cir_options.pgo_gen_path&&!cir_options.pgo_use_path);
    air_features_set(&cir_options.features,AIR_OPT_FEATURE_C_DIRECT_SCALAR_HOMES,
        native_cross_x64&&native_cross_c&&cir_options.scoped_mem2reg&&
        (debug||cir_options.frame_pointer)&&!cir_options.async_unwind&&
        !cir_options.pgo_gen_path&&!cir_options.pgo_use_path&&opt_tier>=2&&
        (direct_scalar_homes>0||(direct_scalar_homes==0&&tune_dispatch)));
    air_features_set(&cir_options.features,AIR_OPT_FEATURE_X64_KEEP_FRAME_CHAIN,
        native_cross_x64&&native_cross_c&&cir_options.frame_pointer&&!cir_options.async_unwind&&
        !cir_options.pgo_gen_path&&!cir_options.pgo_use_path&&!kernel&&opt_tier>=2&&
        (x64_frame_chain>0||(x64_frame_chain==0&&opt_tier>=3)));
    /* The per-module request is not a proof. Publish WIDE_FLOW on an
       individual function only after inspecting its complete dispatch CFG. */
    air_features_set(&cir_options.features,AIR_OPT_FEATURE_WIDE_FLOW,
                     cir_options.large_dispatch_slots&&indirect_ssa>=0);
    /* The backend can rediscover sibling tails after scheduling. Carry the
       producer's choice through that pass rather than only skipping CIR's
       early marker. This opt-out does not change library/JIT defaults. */
    air_features_set(&cir_options.features,AIR_OPT_FEATURE_NO_SIBLING_TCO,
      native_cross_x64 && (!cir_options.sibling_calls || cir_options.async_unwind));
    air_features_set(&cir_options.features,AIR_OPT_FEATURE_X64_BUCKET_LAYOUT,
      native_cross_x64&&!explicit_mabi&&x64_bucket_layout&&opt_tier>=1&&
      !debug&&!cir_options.async_unwind&&!cir_options.pgo_gen_path);
    air_features_set(&cir_options.features,AIR_OPT_FEATURE_C_INLINE_CONSTANT_DISPATCH,
      native_cross_x64&&aggressive&&!explicit_mabi&&inline_constant_dispatch&&
      module.inline_small&&!module.lto&&!dump_cir);
    module.inline_constant_dispatch=air_features_test(&cir_options.features,AIR_OPT_FEATURE_C_INLINE_CONSTANT_DISPATCH);
    air_features_set(&cir_options.features,AIR_OPT_FEATURE_UNROLL_JAM,
      native_cross_x64&&aggressive&&!explicit_mabi&&cir_options.air_unroll&&unroll_jam);
    bool sroa_eligible=native_ssa_policy&&opt_tier>=2&&!debug&&!cir_options.no_sse&&
      !cir_options.pgo_gen_path&&!cir_options.pgo_use_path;
    cir_options.private_scalar_snapshot=native_cross_x64&&opt_tier>=2&&!explicit_mabi&&!kernel&&
      !cir_options.pgo_gen_path&&!cir_options.pgo_use_path&&!module.lto&&private_scalar_snapshot;
    bool sroa_o3=sroa_eligible&&opt_tier==3&&cir_options.scoped_mem2reg&&
      cir_options.schedule!=CIR_SCHEDULE_FAST&&!cir_options.async_unwind&&!module.lto;
    air_features_set(&cir_options.features,AIR_OPT_FEATURE_C_SROA_COPY_OUT,sroa_o3);
    cir_options.sroa_ssa_copy_out=sroa_o3;
    /* Bounded follow-up cleanup uses the C producer's native O3 policy.
       Opt-outs are checked at the consumers; library/JIT and O2 are unchanged. */
    bool iterative_o3=sroa_o3&&native_cross_x64&&!explicit_mabi&&!kernel;
    air_features_set(&cir_options.features,AIR_OPT_FEATURE_C_SCRUB_UNREACHABLE,iterative_o3);
    air_features_set(&cir_options.features,AIR_OPT_FEATURE_C_OUTPUT_INLINE,iterative_o3);
    const char *ssa_fixedpoint_policy=getenv("AIR_C23_SSA_FIXEDPOINT");
    bool iterative_ssa_eligible=sroa_eligible&&cir_options.scoped_mem2reg&&
      cir_options.schedule!=CIR_SCHEDULE_FAST&&!cir_options.async_unwind&&
      !module.lto&&native_cross_x64&&!explicit_mabi&&!kernel;
    bool iterative_ssa=iterative_ssa_eligible&&
      (ssa_fixedpoint_policy?!strcmp(ssa_fixedpoint_policy,"1"):1);
    air_features_set(&cir_options.features,AIR_OPT_FEATURE_CROSS_FIXEDPOINT,iterative_ssa);
    /* Default admits high-yield functions; explicit =1 retains the original
       experimental policy for direct comparisons. =0 vetoes both. */
    air_features_set(&cir_options.features,AIR_OPT_FEATURE_CROSS_FIXEDPOINT_DENSE,
      iterative_ssa&&!ssa_fixedpoint_policy);
    air_features_set(&cir_options.features,AIR_OPT_FEATURE_CROSS_FIXEDPOINT_LITERALS,
      iterative_ssa&&ssa_fp_constants);
    air_features_set(&cir_options.features,AIR_OPT_FEATURE_C_SROA_SNAPSHOT,
      sroa_eligible&&sroa_snapshot);
    air_features_set(&cir_options.features,AIR_OPT_FEATURE_ICACHE_TUNING,
      native_cross_x64&&icache_tuning);
    cir_options.x64_void_return=aggressive&&native_cross_x64&&!explicit_mabi&&x64_void_return;
    air_features_set(&cir_options.features,AIR_OPT_FEATURE_X64_ZEXT32,
      x64_zext32&&native_cross_x64&&opt_tier==3&&cir_options.schedule!=CIR_SCHEDULE_FAST&&
      !explicit_mabi&&!debug&&!cir_options.async_unwind&&
      !cir_options.pgo_gen_path&&!cir_options.pgo_use_path);
    air_features_set(&cir_options.features,AIR_OPT_FEATURE_X64_SCALAR_FP_MEM,
      x64_scalar_fp_mem!=0&&native_cross_x64&&
      opt_tier==3&&cir_options.global_regalloc&&
      !explicit_mabi&&!kernel&&!cir_options.no_sse&&!debug&&!cir_options.async_unwind&&
      !cir_options.pgo_gen_path&&!cir_options.pgo_use_path);
    air_features_set(&cir_options.features,AIR_OPT_FEATURE_NARROW_STORE_LOAD,
        aggressive&&native_cross_x64&&!explicit_mabi&&x64_narrow_store_load);
    air_features_set(&cir_options.features,AIR_OPT_FEATURE_CROSS_SSA,cross_requested);
    air_features_set(&cir_options.features,AIR_OPT_FEATURE_CROSS_ALLOC,alloc_requested);
    /* Explicit bounded AOT leaf policy; parent SSA/allocation vetoes win. */
    air_features_set(&cir_options.features,AIR_OPT_FEATURE_X64_LEAF_LINEAR,
      x64_ra_policy==AIR_X64_RA_LEAF_LINEAR&&native_cross_x64&&opt_tier>=1&&cross_ssa!=0&&cross_alloc!=0&&
      !debug&&!cir_options.async_unwind&&!explicit_mabi&&!module.lto&&
      !cir_options.pgo_gen_path&&!cir_options.pgo_use_path);
    air_features_set(&cir_options.features,AIR_OPT_FEATURE_CROSS_SIMD,
      native_cross_option(cross_simd,aggressive));
    air_features_set(&cir_options.features,AIR_OPT_FEATURE_CROSS_LOOP_LOANS,
      native_cross_x64&&native_cross_option(cross_loop_loans,aggressive));
    air_features_set(&cir_options.features,AIR_OPT_FEATURE_REGIONAL_SPLIT,
      native_cross_x64&&native_cross_option(regional_split,aggressive)&&!debug&&!cir_options.async_unwind);
    air_features_set(&cir_options.features,AIR_OPT_FEATURE_CROSS_SNAPSHOTS,
      cir_options.cross_snapshots);
    air_features_set(&cir_options.features,AIR_OPT_FEATURE_CROSS_DIRECT_EXPORTS,
      cir_options.cross_direct_exports);
    air_features_set(&cir_options.features,AIR_OPT_FEATURE_CROSS_EDGE_TRANSFERS,
      native_cross_x64&&native_cross_option(cross_edge_transfers,cross_default));
    /* Preserve selector parser tier/default/last-option rules; publish
       these requests only in the typed descriptor for marked native C. */
    air_features_set(&cir_options.features,AIR_OPT_FEATURE_KEEP_X,
      native_cross_x64&&(cir_options.x64_select&AIR_X64_SELECT_PAIR_KEEP_X));
    air_features_set(&cir_options.features,AIR_OPT_FEATURE_STRIPE_TILE,
      native_cross_x64&&(cir_options.x64_select&AIR_X64_SELECT_PAIR_TILE));
    cir_options.x64_select&=(uint8_t)~(AIR_X64_SELECT_PAIR_KEEP_X|AIR_X64_SELECT_PAIR_TILE);
  }
  /* These are frontend-consumed feature requests, not ISA properties.
   * The certificate veto applies also to RV64 and other RISC producers,
   * independently of the cross-SSA feature-record attestation above. */
  air_features_set(&cir_options.features,AIR_OPT_FEATURE_DOMINATED_FACTS,dominated_facts);
  air_features_set(&cir_options.features,AIR_OPT_FEATURE_NO_SCHED_HAZARD_CERT,!sched_hazard_cert);
  /* A custom RISC profile may move arguments or saved registers into the
     jump scratch or across the epilogue. Leave those tail calls alone. */
  bool native_risc_tail=(o.target==FE_TARGET_AARCH64&&active_abi.preset==AIR_ABI_AAPCS64)||
                        (o.target==FE_TARGET_RV64&&active_abi.preset==AIR_ABI_LP64D);
  if((o.target==FE_TARGET_AARCH64||o.target==FE_TARGET_RV64)&&
     (!native_risc_tail||o.holyc||o.jit))cir_options.sibling_calls=false;
  bool direct_risc_eligible=native_risc_tail&&opt_tier>=2&&!debug&&!kernel&&
    !o.holyc&&!o.jit&&!emit_llvm_ir&&!emit_air_bc&&!emit_wasm&&
    !cir_options.pgo_gen_path&&!cir_options.pgo_use_path;
  if(direct_risc_frame_offsets>0&&!direct_risc_eligible)
    fe_error((SrcLoc){0},"--air-c-direct-risc-frame-offsets requires optimized native AArch64/RV64 C without debug, kernel or PGO");
  /* Source normalization on RV64 does not mark its backend with the
     native x64/AArch64 cross policy. The frontend consumes this ID directly. */
  cir_options.direct_risc_frame_offsets=direct_risc_eligible&&
    native_cross_option(direct_risc_frame_offsets,cir_options.aggressive_aot);
  air_features_set(&cir_options.features,AIR_OPT_FEATURE_DIRECT_RISC_FRAME,
    cir_options.direct_risc_frame_offsets);
  if(direct_risc_eligible&&o.target==FE_TARGET_RV64)cir_options.features_valid=true;
  module.tail_cond_returns=cir_options.sibling_calls&&!debug&&!kernel&&
                          !cir_options.async_unwind&&!emit_air_bc&&
                          !emit_wasm&&!o.holyc&&!o.jit&&!o.assembler_i386&&
                          ((active_abi.preset==AIR_ABI_SYSV&&o.target==FE_TARGET_X86_64)||
                           native_risc_tail);
  if(freestanding_memory&&(o.hosted||o.target!=FE_TARGET_X86_64||o.assembler_i386||
       o.x64_default_ms_abi||emit_llvm_ir||emit_air_bc||emit_wasm||o.jit||o.holyc||
       kernel||cir_options.no_sse||o.no_sse2))
    fe_error((SrcLoc){0},"--air-freestanding-memory requires -ffreestanding native Linux x86-64 SysV userspace with SSE2");
  module.freestanding_memory=freestanding_memory;
  module.fixed_memory_builtins=fixed_memory_builtins && o.target==FE_TARGET_X86_64 &&
    !o.assembler_i386 && !emit_air_bc && !emit_wasm;
  /* Native C emission is x86-64. Assembler preprocessing profiles have
     already returned. Do not infer this from overridable source macros. */
  if(opt_tier>=2&&!kernel&&!debug)
    module.constant_byte_order=o.target==FE_TARGET_S390X?CIR_BYTES_BIG:CIR_BYTES_LITTLE;
  if(emit_llvm_ir) {
    module.llvm_source_name=o.diagnostic_main_file?o.diagnostic_main_file:in;
    cir_llvm_collect_prototypes(&module,program,o.hosted);
    llvm_collect_inline_attrs(&module,program);
    for(Var *v=program;v;v=v->next){
      /* AIR's function descriptors no longer retain old-style definition,
         nested/static-chain, transparent-union or address-space spelling.
         Decline these at the source boundary rather than silently accepting
         an ABI after its identifying metadata has been erased. */
      if(v->kind==V_FUNCTION&&v->defined){
        const Type *t=v->type;
        if(!t||t->kind!=TY_FN||!t->prototype||t->old_style||fe_var_lexical_owner(v))
          fe_error(v->loc,"AIR LLVM requires a fixed C prototype and no nested function: %s",v->name);
        if(t->base->address_space)
          fe_error(v->loc,"AIR LLVM does not support address-space results: %s",v->name);
        for(const Var *p=t->params;p;p=p->next)
          if(p->type->transparent_union||p->type->address_space)
            fe_error(v->loc,"AIR LLVM does not support this parameter ABI: %s",v->name);
      }
      if(v->kind==V_OBJECT&&!v->defined&&!v->internal&&!v->tls&&v->name)
        fe_strpush(&module.llvm_external_objects,fe_var_asm_name(v)?fe_var_asm_name(v):v->name);
      const FeAttrs *va=fe_var_attrs(v);
      if(va&&(va->used||va->retain||
         (v->kind==V_FUNCTION&&(va->noipa||
          (va->returns_twice&&v->defined&&!v->inline_only)))))
        fe_error(v->loc,"LLVM emission does not support this symbol attribute: %s",
                 v->name?v->name:"<anonymous>");
    }
  }
  /* Native fixed byte wrappers must reach the CIR proof before the
     bounded AST unroller erases their exact counted-loop shape. */
  bool native_byte_loops=opt_tier>=2&&!debug&&!kernel&&
                         o.target==FE_TARGET_X86_64;
  module.native_byte_loops=native_byte_loops;
  module.merge_switch_returns=opt_tier>=2&&!debug&&!kernel&&is_native_air&&
                              !cir_options.pgo_gen_path&&!cir_options.pgo_use_path;
  {
    const char *census=getenv("AIR_MEM_ORIGIN_CENSUS"); /* diagnostics only */
    module.direct_scalar_params=(opt_tier>=1&&!debug&&direct_scalar);
    /* Keep original typed entry values instead of manufacturing homes.
       Both native and LLVM producers use this explicit source policy. */
    air_features_set(&cir_options.features,AIR_OPT_FEATURE_DIRECT_ENTRY_LOCALS,
      module.direct_scalar_params&&native_cross_option(direct_locals,cir_options.aggressive_aot));
    module.direct_scalar_locals=air_features_test(&cir_options.features,AIR_OPT_FEATURE_DIRECT_ENTRY_LOCALS);
    module.mem_origin_census=census&&*census&&strcmp(census,"0")!=0;
  }
  /* Three live words are a separate profitability decision. At O2 only
     eliminate single-word staging, leaving aggregate copies intact. */
  module.pair_leaves=native_cross_c&&native_cross_x64&&opt_tier>=2&&direct_scalar_homes>=0&&
    cir_options.scoped_mem2reg&&!cir_options.async_unwind&&!cir_options.frame_pointer&&!debug&&
    !cir_options.pgo_gen_path&&!cir_options.pgo_use_path&&!module.lto&&
    cir_options.schedule!=CIR_SCHEDULE_FAST;
  module.sroa_word_copy_out=cir_options.sroa_ssa_copy_out&&cir_options.scoped_mem2reg;
  module.sroa_record_snapshot=opt_tier==3&&cir_options.scoped_mem2reg&&
    !cir_options.async_unwind&&!module.lto&&
    air_features_test(&cir_options.features,AIR_OPT_FEATURE_C_SROA_SNAPSHOT);
  if(sanitize&&(!o.hosted||o.target!=FE_TARGET_X86_64||!is_native_air||o.jit||o.holyc||module.lto||kernel))
    fe_error((SrcLoc){0},"native sanitizers currently require hosted x86-64 SysV C AOT");
  module.sanitizer=sanitize;module.sanitizer_recover=sanitize_recover;module.sanitizer_wrapv=cir_options.wrapv;
  module.sanitizer_strict_flex=o.strict_flex_arrays;module.sanitizer_scope=sanitize_scope;
  if(sanitize){
    /* Do not erase observable sanitizer checks using early source-only
       shortcuts. Ordinary native backend optimization still applies. */
    module.inline_small=false;module.inline_branchy=false;module.inline_constant_dispatch=false;
    module.unroll_loops=false;module.peel_loops=false;module.constant_byte_order=CIR_BYTES_UNKNOWN;
    module.native_byte_loops=false;module.tail_cond_returns=false;module.pair_leaves=false;
    module.sroa_word_copy_out=false;module.sroa_record_snapshot=false;
  }
  fe_lower_cir(&module,program,default_visibility);
  if(sanitize){cir_instrument_sanitizers(&module,sanitize,cir_options.wrapv,in);cir_verify(&module);}
  /* Reuse upstream branch/empty-forwarder discovery, but admit only
     explicit source UB terminators in the source-owned proof path. */
  if((cir_options.vplan_early_canonicalize&&o.distinct_unreachable&&cir_options.loop_vectorize)||
     (emit_llvm_ir&&o.distinct_unreachable&&opt_tier>=2&&!debug&&!kernel)){
    cir_verify(&module);
    cir_optimize_source_unreachable_branches(&module);
    cir_verify(&module);
  }
  if(opt_tier>=2&&!debug&&!kernel&&!emit_llvm_ir&&!emit_air_bc&&
     o.target!=FE_TARGET_WASM32&&o.target!=FE_TARGET_WASM64&&!module.file_asm.len){
    bool changed=false;
    for(size_t j=0;j<module.len;j++)changed|=cir_popcount_loop(module.fns[j]);
    if(changed)cir_verify(&module);
  }
  if(opt_tier>=2&&!debug&&!kernel){
    /* Legacy CIR conflates source UB and genuine traps. Preserve old bytes
       only in explicit legacy mode; the distinct-marker mode must never
       delete a real trap using the old indiscriminate branch fold. */
    if(!o.distinct_unreachable&&!emit_llvm_ir)cir_optimize_unreachable_branches(&module);
    cir_optimize_terminal_returns(&module);
  }
  if(opt_tier>=2&&module.tail_cond_returns&&!emit_llvm_ir&&!module.lto&&
     o.target==FE_TARGET_X86_64&&!cir_options.pgo_gen_path&&!cir_options.pgo_use_path&&
     !module.file_asm.len&&!module.nlinks){
    if(cir_optimize_self_tail_loops(&module,executable_bindings||pie||!pic))
      cir_verify(&module);
  }
  /* cir_options.target is the native backend selector, and remains x86
     for targets that use a separate frontend or serialized output path. */
  if((private_copy_loop||native_byte_loops)&&!module.file_asm.len){
    bool verified=false;
    for(size_t j=0;j<module.len;j++){
      CirFn *f=module.fns[j];
      bool pair=native_byte_loops&&f->source_restrict_byte_pair&&f->len==5;
      CirId fill=native_byte_loops?cir_fixed_byte_fill_head(f,!verified||private_copy_loop):0;
      if(!private_copy_loop&&!pair&&!fill)continue;
      if(!verified){cir_verify(&module);verified=true;}
      if(private_copy_loop)(void)cir_private_copy_loop(f);
      if(pair)(void)cir_restrict_byte_copy_loop(f);
      if(fill)(void)cir_rewrite_fixed_byte_fill(f,fill);
    }
  }
  if(emit_llvm_ir){
    cir_verify(&module);
    /* The common backend builds and validates the whole module once.  Only
       open the final output after acceptance; no legacy emitter or extra
       temp-file roundtrip. */
    char *text=NULL;size_t len=0;
    const char *why=cir_emit_air_llvm_str(&text,&len,&module);
    if(why)fe_error((SrcLoc){0},"AIR LLVM emission: %s",why);
    FILE *f=fe_open_output(out);
    if(fwrite(text,1,len,f)!=len){free(text);fe_error((SrcLoc){0},"output write failed");}
    free(text);finish(f);return 0;
  }
  if (dump_cir) {
    cir_verify(&module);
    FILE *f=fe_open_output(out); cir_dump(f,&module); finish(f); return 0;
  }
  if (emit_wasm) finish(cir_compile_wasm_module(&module,&cir_options,out));
  else if (emit_air_bc) finish(cir_compile_airbc(&module,airbc_entry,out));
  else if (emit_air_obj) finish(cir_compile_air_object(&module,&cir_options,in,out));
  else finish(cir_compile_air(&module,&cir_options,out));
#if defined(AIR_ENABLE_REFLECTION)
  if(reflect_output) {
    uint8_t *bytes=NULL;
    size_t size=0;
    if(!fe_reflect_encode_section(&bytes,&size))
      fe_error((SrcLoc){0},"cannot serialize AIR reflection metadata");
    FILE *f=fopen(reflect_output,"wbx");
    if(!f) fe_error((SrcLoc){0},"cannot open AIR reflection output: %s",reflect_output);
    bool wrote=fwrite(bytes,1,size,f)==size;
    int closed=fclose(f);
    free(bytes);
    if(!wrote||closed) {
      unlink(reflect_output);
      fe_error((SrcLoc){0},"cannot write AIR reflection output: %s",reflect_output);
    }
  }
#endif
  return 0;
}
