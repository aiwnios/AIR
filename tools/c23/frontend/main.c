#include "cir.h"
#include "cir_llvm.h"
#include "cir_full_lto.h"
#include "cir_full_artifact.h"
#include "lto_backend_options.h"
#include "../debug_flags.h"
#include "../lto_protocol.h"
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

extern void fe_diagnostics(bool quiet,bool werror);

static const char *argument(int argc,char **argv,int *i) {
  if (*i+1 == argc) fe_error((SrcLoc){0},"%s needs an argument",argv[*i]);
  return argv[++*i];
}

static bool pref(const char *s,const char *p) { return !strncmp(s,p,strlen(p)); }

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

/* The native driver only requests this contract for a hosted executable,
 * without unresolved object/archive inputs, wrapping or linker scripts.
 * The CIR merger still checks that each merged definition is unique. */
static bool full_exec_definition(const char *name,void *opaque) {
  (void)name;(void)opaque;
  return true;
}

static void read_full_artifact(const char *path,CirFullArtifact *artifact,CirOptions *compiled) {
  FILE *f=fopen(path,"rb");
  if(!f)fe_error((SrcLoc){0},"cannot open AIR Full LTO artifact: %s",path);
  if(fseek(f,0,SEEK_END)!=0)
    fe_error((SrcLoc){0},"cannot seek AIR Full LTO artifact: %s",path);
  long len=ftell(f);
  if(len<=AIR_LTO_OPTION_BYTES||len>CIR_FULL_ARTIFACT_MAX+AIR_LTO_OPTION_BYTES||fseek(f,0,SEEK_SET)!=0)
    fe_error((SrcLoc){0},"invalid AIR Full LTO artifact size: %s",path);
  unsigned char *bytes=malloc((size_t)len);
  if(!bytes)fe_error((SrcLoc){0},"out of memory reading AIR Full LTO artifact");
  if(fread(bytes,1,(size_t)len,f)!=(size_t)len||fclose(f))
    fe_error((SrcLoc){0},"cannot read AIR Full LTO artifact: %s",path);
  if(!air_lto_options_read(bytes,(size_t)len,compiled))
    fe_error((SrcLoc){0},"invalid AIR Full LTO artifact backend options: %s",path);
  const char *why=cir_full_artifact_read(bytes+AIR_LTO_OPTION_BYTES,
                                       (size_t)len-AIR_LTO_OPTION_BYTES,artifact);
  free(bytes);
  if(why)fe_error((SrcLoc){0},"invalid AIR Full LTO artifact %s: %s",path,why);
  if(!artifact->module.lto)
    fe_error((SrcLoc){0},"artifact lacks Full LTO lowering metadata: %s",path);
}

int main(int argc,char **argv) {
  FeOptions o={.c23=true,.gnu=true,.hosted=true};
  const char *in=NULL,*out="-",*depout=NULL,*target=NULL,*ignored_debug=NULL;
  const char *lto_own=NULL;
  Strs lto_peers={0}, full_units={0};
  bool full_executable=false,full_object_input=false,thin_object_input=false;
  const char *full_save=NULL;
  bool lto_export=false,thin_export=false,emit_llvm_ir=false;
  bool end=false,preprocess=false,syntax=false,dep=false,dep_only=false,no_system=false,phony=false;
  bool standard_dirs=true,is_signed_char=true,asm_source_lines=false,no_line_markers=false;
  bool signaling_nans=false,optimize_switches=false,exceptions=false;
  int inline_small=-1;
  bool debug=false,dump_cir=false, kernel=false, pic=true, pie=false, conserve_stack=false, unroll_loops=false, peel_loops=false, trace_tails=false;
  unsigned pic_level=0, opt_tier=0;
  int shared_ssa=0,shared_licm=0,scoped_mem2reg=0;
  bool schedule_set=false;
  bool kernel_stack8=false,no_red_zone=false,prune_orphan_statics=false;
  CirOptions cir_options={0};
  const char *standard="202311L";
  fe_strpush(&o.defines,"__AIRCC__=1");
  for (int i=1;i<argc;++i) {
    const char *a=argv[i];
    if (end || a[0]!='-' || !a[1]) {
      if (in) fe_error((SrcLoc){0},"expected exactly one input translation unit");
      in=a; continue;
    }
    if (!strcmp(a,"--")) { end=true; continue; }
    if (pref(a,"-std=")) {
      const char *s=a+5;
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
      if (!strcmp(a+6,"sysv")) o.x64_default_ms_abi=false;
      else if (!strcmp(a+6,"ms")) o.x64_default_ms_abi=true;
      else fe_error((SrcLoc){0},"-mabi= expects sysv or ms");
    }
    else if(!strcmp(a,"-mbmi")||!strcmp(a,"-mno-bmi")||!strcmp(a,"-mbmi2")||!strcmp(a,"-mno-bmi2")){
      unsigned char bit=a[strlen(a)-1]=='2'?FE_X64_BMI2:FE_X64_BMI;
      if(!strncmp(a,"-mno-",5))o.x64_isa&=(unsigned char)~bit;
      else o.x64_isa|=bit;
    }
    else if (!strcmp(a,"-mno-sse") || !strcmp(a,"-mno-sse2")) cir_options.no_sse=true;
    else if (!strcmp(a,"-mno-80387") || !strcmp(a,"-mno-fp-ret-in-387")) cir_options.no_x87=true;
    else if (!strcmp(a,"-mlong-double-64")) o.long_double_64=true;
    else if (!strcmp(a,"-mlong-double-80")) o.long_double_64=false;
    else if(!strcmp(a,"-mgeneral-regs-only")) cir_options.no_sse=cir_options.no_x87=true;
    else if(!strcmp(a,"-mskip-rax-setup"))cir_options.skip_rax_setup=true;
    else if(!strcmp(a,"-mno-skip-rax-setup"))cir_options.skip_rax_setup=false;
    else if(!strcmp(a,"-mpreferred-stack-boundary=3"))kernel_stack8=true;
    else if(!strcmp(a,"-mno-red-zone"))no_red_zone=true;
    else if(!strcmp(a,"-mno-mmx")||!strcmp(a,"-mno-avx")||
            !strcmp(a,"-mno-avx2")||!strcmp(a,"-mno-3dnow")) {
      /* AIR's baseline pushes/allocates all local storage, and never
         enables MMX, 3DNow or AVX implicitly. */
    }
    else if(!strcmp(a,"-fno-instrument-functions")) {
      /* AIR never inserts implicit function entry/exit profiling hooks. */
    }
    else if(!strcmp(a,"-fasynchronous-unwind-tables"))cir_options.async_unwind=true;
    else if(!strcmp(a,"-fno-asynchronous-unwind-tables"))cir_options.async_unwind=false;
    else if(!strcmp(a,"-mtune=generic")||
            !strcmp(a,"-fno-unwind-tables")||!strcmp(a,"-fno-delete-null-pointer-checks")||
            !strcmp(a,"-fno-strict-overflow")||!strcmp(a,"-fno-stack-check")) {
      /* Generic scheduling, no unwind/stack-check table instrumentation,
         and no pointer/overflow UB assumptions are baseline AIR invariants. */
    }
    else if(!strcmp(a,"-fwrapv")||!strcmp(a,"-fno-wrapv")) {
      /* AIR signed add/sub/mul are modular at the result width and the
         optimizer does not assume these operations cannot overflow. Do
         not change ICE rules, signed division, shifts or pointer math. */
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
    else if(!strcmp(a,"-funroll-loops"))unroll_loops=true;
    else if(!strcmp(a,"-fno-unroll-loops"))unroll_loops=false;
    else if(!strcmp(a,"-fpeel-loops"))peel_loops=true;
    else if(!strcmp(a,"-fno-peel-loops"))peel_loops=false;
    else if(!strcmp(a,"--optimize-switches"))optimize_switches=true;
    else if(!strcmp(a,"--forward-local-stores"))cir_options.forward_local_stores=true;
    else if(!strcmp(a,"--prefer-c-fallthrough"))cir_options.prefer_c_fallthrough=true;
    else if(!strcmp(a,"--air-c-mem2reg"))cir_options.scalar_mem2reg=true;
    else if(!strcmp(a,"--no-air-c-mem2reg"))cir_options.scalar_mem2reg=false;
    else if(!strcmp(a,"--air-c-scoped-mem2reg"))scoped_mem2reg=1;
    else if(!strcmp(a,"--no-air-c-scoped-mem2reg"))scoped_mem2reg=-1;
    else if(!strcmp(a,"--air-global-ssa")||!strcmp(a,"--no-air-global-ssa"))
      shared_ssa=!strcmp(a,"--air-global-ssa")?1:-1;
    else if(!strcmp(a,"--air-licm")||!strcmp(a,"--no-air-licm"))
      shared_licm=!strcmp(a,"--air-licm")?1:-1;
    else if(!strcmp(a,"-O")||!strcmp(a,"-O1"))opt_tier=1;
    else if(!strcmp(a,"-O2")||!strcmp(a,"-O3"))opt_tier=2;
    else if(!strcmp(a,"-O0")||!strcmp(a,"-Og")||!strcmp(a,"-Os")||!strcmp(a,"-Oz"))opt_tier=0;
    else if(!strcmp(a,"-ftracer"))trace_tails=true;
    else if(!strcmp(a,"-fno-tracer"))trace_tails=false;
    else if(!strcmp(a,"-fconserve-stack"))conserve_stack=true;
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
    else if(pref(a,"-Wframe-larger-than=")){
      char *end;const char *v=strchr(a,'=')+1;unsigned long n=strtoul(v,&end,10);
      if(end==v||*end||n>0xffffffffUL)fe_error((SrcLoc){0},"invalid stack-frame warning threshold");
      cir_options.warn_frame_gt=(unsigned)n;
    }
    else if(!strcmp(a,"-fcf-protection=none")) {
      /* AIR's x86-64 backend does not instrument indirect branches or
         returns with CET, and does not advertise __CET__. */
    }
    else if (!strcmp(a,"-finline-small-functions")) inline_small=1;
    else if (!strcmp(a,"-fno-inline-small-functions")||!strcmp(a,"-fno-inline")) inline_small=0;
    else if (!strcmp(a,"--prune-orphan-statics")) prune_orphan_statics=true;
    else if (!strcmp(a,"--emit-cir")) dump_cir=true;
    else if (!strcmp(a,"--emit-llvm-ir")) emit_llvm_ir=true;
    else if (!strcmp(a,"--emit-air-asm")) dump_cir=false;
    else if (!strcmp(a,"--air-full-executable")) full_executable=true;
    else if (!strcmp(a,"--air-full-object-input")) full_object_input=true;
    else if (!strcmp(a,"--air-thin-object-input")) thin_object_input=true;
    else if (pref(a,"--air-full-save=")) {
      if(full_save||!a[16]||!strcmp(a+16,"-"))
        fe_error((SrcLoc){0},"invalid AIR Full LTO artifact destination");
      full_save=a+16;
    }
    else if (pref(a,"--air-full-unit=")) {
      if(!a[16]||full_units.len>=AIR_C23_LTO_MAX_UNITS-1)
        fe_error((SrcLoc){0},"invalid or too many Full LTO units");
      fe_strpush(&full_units,a+16);
    }
    else if (!strcmp(a,"--air-thin-export")) {lto_export=true;thin_export=true;}
    else if (!strcmp(a,"--air-lto-export")) lto_export=true;
    else if (pref(a,"--air-lto-own=")) {
      if(lto_own||!a[14])fe_error((SrcLoc){0},"invalid AIR LTO own summary argument");
      lto_own=a+14;
    } else if (pref(a,"--air-lto-peer=")) {
      if(!a[15]||lto_peers.len>=AIR_C23_LTO_MAX_UNITS-1)
        fe_error((SrcLoc){0},"invalid AIR LTO peer summary argument");
      fe_strpush(&lto_peers,a+15);
    }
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
    else if (!strcmp(a,"--embed-dir") || !strcmp(a,"--embed-directory"))
      fe_strpush(&o.embed_dirs,argument(argc,argv,&i));
    else if (pref(a,"--embed-dir=") || pref(a,"--embed-directory="))
      fe_strpush(&o.embed_dirs,strchr(a,'=')+1);
    else if (!strcmp(a,"-w")) o.quiet=true;
    else if (!strcmp(a,"-Wno-pedantic")) o.warn_pedantic=false;
    else if (!strcmp(a,"-Wc11-c23-compat") || !strcmp(a,"-Wc11-c2x-compat")) o.warn_c11_c23=1;
    else if (!strcmp(a,"-Wno-c11-c23-compat") || !strcmp(a,"-Wno-c11-c2x-compat")) o.warn_c11_c23=-1;
    else if (!strcmp(a,"-Wc23-c2y-compat")||!strcmp(a,"-Wpre-c2y-compat")) o.warn_c23_c2y=1;
    else if (!strcmp(a,"-Wno-c23-c2y-compat")||!strcmp(a,"-Wno-pre-c2y-compat")) o.warn_c23_c2y=-1;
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
    else if(!strcmp(a,"-fno-builtin")||!strcmp(a,"-fno-builtin-alloca"))o.no_builtin_alloca=true;
    else if (!strcmp(a,"-fno-strict-aliasing") ||
             !strcmp(a,"-fno-stack-protector")) {
      /* Baseline codegen uses no TBAA, no ordinary libc call recognition,
         and no implicit stack canary. */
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
    else if (!strcmp(a,"-fno-common")) { /* Tentative storage is defined by this frontend. */ }
    else if (!strcmp(a,"-ffunction-sections") || !strcmp(a,"-fno-function-sections"))
      cir_options.function_sections=!strcmp(a,"-ffunction-sections");
    else if (!strcmp(a,"-fdata-sections") || !strcmp(a,"-fno-data-sections"))
      cir_options.data_sections=!strcmp(a,"-fdata-sections");
    /* Native x86 floating instructions preserve signaling exceptions; AIR
       does not use a fast-math mode that assumes signaling NaNs impossible. */
    else if (!strcmp(a,"-fsignaling-nans")) signaling_nans=true;
    else if (!strcmp(a,"-fno-signaling-nans")) signaling_nans=false;
    else if (!strcmp(a,"-fsigned-char")) is_signed_char=true;
    else if (!strcmp(a,"-funsigned-char")) is_signed_char=false;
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
  cir_options.scalar_mem2reg &= opt_tier>=2;
  /* Keep the explicitly selected legacy pass available. An explicit scoped
     setting takes precedence over the tier default. */
  cir_options.scoped_mem2reg=opt_tier>=2 &&
    (scoped_mem2reg>0 || (!scoped_mem2reg && !cir_options.scalar_mem2reg));
  if(shared_ssa>0&&!opt_tier)
    fe_error((SrcLoc){0},"--air-global-ssa requires -O1, -O2 or -O3");
  if(shared_licm>0&&opt_tier<2)
    fe_error((SrcLoc){0},"--air-licm requires -O2 or -O3");
  cir_options.shared_ssa=opt_tier>=1&&shared_ssa>=0;
  cir_options.leaf_ssa=opt_tier==1;
  cir_options.shared_licm=opt_tier>=2&&shared_licm>=0;
  if(!schedule_set)cir_options.schedule=opt_tier>=2?CIR_SCHEDULE_EGRAPH:CIR_SCHEDULE_FAST;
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
  if (o.keep_comments && !preprocess) fe_error((SrcLoc){0},"-C requires -E");
  if (o.dump_macros && !preprocess) fe_error((SrcLoc){0},"-dM requires -E");
  fe_diagnostics(o.quiet,o.werror);
  if (standard) {
    char v[40];
    snprintf(v,sizeof v,"__STDC_VERSION__=%s",standard);
    fe_strpush(&o.defines,fe_copy(v,strlen(v)));
  }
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
  if (standard_dirs) {
    const char *bundled=getenv("AIRC23_INCLUDE");
    if (!o.assembler_i386&&bundled&&*bundled) fe_strpush(&o.system_dirs,bundled);
    const char *target_headers=o.assembler_i386?"/usr/include/i386-linux-gnu":"/usr/include/x86_64-linux-gnu";
    if(!access(target_headers,R_OK))fe_strpush(&o.system_dirs,target_headers);
    fe_strpush(&o.system_dirs,"/usr/local/include");
    fe_strpush(&o.system_dirs,"/usr/include");
  }
  bool lto=lto_export||lto_own;
  if((lto_export&&(lto_own||lto_peers.len))||(!lto_export&&!!lto_own!=!!lto_peers.len))
    fe_error((SrcLoc){0},"invalid AIR LTO summary mode");
  if(lto&&(opt_tier<2||inline_small==0||dep||preprocess||syntax||dump_cir||debug||kernel||
           o.assembler_cpp||o.x64_default_ms_abi||o.x64_isa||!o.hosted))
    fe_error((SrcLoc){0},"AIR LTO requires hosted optimized x86-64 SysV C with inlining enabled");
  o.standard_year=standard?(unsigned)strtoul(standard,NULL,10)/100:1989;
  if(o.standard_year<1999&&o.gnu89_inline<0)fe_error((SrcLoc){0},"ISO inline rules require C99 or later");
  if(full_executable!=!!full_units.len)
    fe_error((SrcLoc){0},"AIR Full LTO needs a primary and at least one peer unit");
  if((full_object_input&&!full_executable)||(full_save&&full_executable)||
     (thin_object_input&&(full_executable||full_save||!lto||(lto_export&&!thin_export))))
    fe_error((SrcLoc){0},"invalid AIR Full LTO artifact mode");
  if((full_executable||full_save)&&(lto||opt_tier<2||dep||preprocess||syntax||dump_cir||debug||kernel||
       inline_small==0||o.assembler_cpp||o.x64_default_ms_abi||o.x64_isa||!o.hosted))
    fe_error((SrcLoc){0},"AIR Full LTO requires hosted optimized x86-64 SysV C");
  if((full_object_input||full_save||thin_object_input)&&(cir_options.code_model!=CIR_PIC||
       cir_options.function_sections||cir_options.data_sections))
    fe_error((SrcLoc){0},"AIR Full LTO object transport requires default PIC and section policy");
  if(thin_object_input){
    CirFullArtifact unit={0};
    CirOptions compiled;
    read_full_artifact(in,&unit,&compiled);
    compiled.frame_pointer|=cir_options.frame_pointer;
    compiled.async_unwind|=cir_options.async_unwind;
    if(thin_export){
      FILE *f=fe_open_output(out);
      cir_thin_export(f,&unit.module);
      finish(f);
    }else{
      /* The wire reader owns slabs; CIR inlining replaces and frees
       * instruction arrays. Give the optimizer independently owned copies. */
      CirModule m=unit.module;
      m.fns=fe_alloc(m.len*sizeof(*m.fns));
      m.cap=m.len;
      for(size_t i=0;i<m.len;i++){
        const CirFn *src=unit.module.fns[i];
        CirFn *fn=fe_alloc(sizeof(*fn));*fn=*src;
        fn->blocks=fe_alloc(fn->len*sizeof(*fn->blocks));fn->cap=fn->len;
        for(size_t j=0;j<fn->len;j++){
          CirBlock *b=&fn->blocks[j];*b=src->blocks[j];
          b->inst=fe_alloc(b->len*sizeof(*b->inst));b->cap=b->len;
          if(b->len)memcpy(b->inst,src->blocks[j].inst,b->len*sizeof(*b->inst));
        }
        m.fns[i]=fn;
      }
      cir_lto_import(&m,lto_own,&lto_peers);
      finish(cir_compile_air(&m,&compiled,out));
    }
    cir_full_artifact_dispose(&unit);
    return 0;
  }
  if(full_object_input) {
    CirFullArtifact artifacts[AIR_C23_LTO_MAX_UNITS]={0};
    CirModule *modules[AIR_C23_LTO_MAX_UNITS]={0};
    CirOptions combined={0};
    for(size_t i=0;i<=full_units.len;i++){
      const char *path=i?full_units.data[i-1]:in;
      CirOptions compiled;
      read_full_artifact(path,&artifacts[i],&compiled);
      if(!i)combined=compiled;
      else if(!air_lto_options_join(&combined,&compiled))
        fe_error((SrcLoc){0},"conflicting AIR Full LTO artifact backend options: %s",path);
      modules[i]=&artifacts[i].module;
    }
    combined.frame_pointer|=cir_options.frame_pointer;
    combined.async_unwind|=cir_options.async_unwind;
    CirModule merged={0};
    const char *why=cir_full_merge(&merged,modules,1+full_units.len,
                                  full_exec_definition,NULL,NULL);
    if(why)fe_error((SrcLoc){0},"AIR Full LTO cannot merge artifacts: %s",why);
    finish(cir_compile_air(&merged,&combined,out));
    for(size_t i=0;i<=full_units.len;i++)cir_full_artifact_dispose(&artifacts[i]);
    return 0;
  }
  if(emit_llvm_ir&&(lto||full_executable||full_save||dep||preprocess||syntax||
       dump_cir||debug||kernel||o.assembler_cpp||o.x64_default_ms_abi||o.x64_isa||!o.hosted||
       o.long_double_64||!pic||pic_level||no_red_zone||cir_options.frame_pointer||
       signaling_nans||cir_options.no_sse||cir_options.no_x87||cir_options.skip_rax_setup||
       cir_options.async_unwind||cir_options.function_sections||cir_options.data_sections||
       cir_options.fn_align_log2))
    fe_error((SrcLoc){0},"LLVM emission requires the default hosted x86-64 SysV backend policy");
  o.emit_pragmas=preprocess&&!dep_only&&!o.dump_macros&&!o.assembler_cpp;
  o.parse_target_pragmas=!preprocess&&!dep_only&&!o.assembler_cpp;
  o.reject_fp_env_pragmas=emit_llvm_ir;
  FeOptions unit_options=o;
  o.llvm_ir=emit_llvm_ir;
  Tokens t=fe_pp(in,fe_read(in),&o);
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
  if(syntax)o.unused_const=-1; /* GCC diagnoses unused file objects when emitting. */
  Var *program=fe_parse(&t,&o);
  if (fe_semantic_failed()) return 1;
  if (syntax) return 0;
  if(debug)cir_options.debug_input=in;
  CirModule module={.prune_orphan_statics=prune_orphan_statics,.optimize_switches=optimize_switches,.inline_small=!kernel&&(inline_small>=0?inline_small:opt_tier>=2),.kernel_image=kernel,.conserve_stack=conserve_stack,.unroll_loops=unroll_loops&&!kernel&&!cir_options.async_unwind,.peel_loops=peel_loops,.trace_tails=trace_tails};
  module.lto=lto||full_executable||full_save;
  /* Native C emission is x86-64. Assembler preprocessing profiles have
     already returned. Do not infer this from overridable source macros. */
  if(opt_tier>=2&&!kernel&&!debug)module.constant_byte_order=CIR_BYTES_LITTLE;
  CirModule initial=module;
  if(emit_llvm_ir) {
    module.llvm_source_name=o.diagnostic_main_file?o.diagnostic_main_file:in;
    cir_llvm_collect_prototypes(&module,program);
    for(Var *v=program;v;v=v->next){
      if(v->kind==V_FUNCTION&&v->internal&&v->defined&&v->referenced&&
         v->name&&!strcmp(v->name,"__air_va_take"))
        fe_error(v->loc,"LLVM emission cannot reuse preexpanded native va_arg; compile the C source directly");
      if(v->kind==V_OBJECT&&!v->defined&&!v->internal&&!v->tls&&v->name)
        fe_strpush(&module.llvm_external_objects,v->asm_name?v->asm_name:v->name);
      if(v->attrs&&(v->attrs->used||v->attrs->retain||
         (v->kind==V_FUNCTION&&(v->attrs->always_inline||v->attrs->noinline||
          v->attrs->noipa_at.path||v->attrs->returns_twice))))
        fe_error(v->loc,"LLVM emission does not support this symbol attribute: %s",
                 v->name?v->name:"<anonymous>");
    }
  }
  fe_lower_cir(&module,program);
  if(emit_llvm_ir){
    cir_verify(&module);
    FILE *f=fe_open_output(out);
    const char *why=cir_emit_llvm(f,&module);
    if(why)fe_error((SrcLoc){0},"LLVM emission: %s",why);
    finish(f);return 0;
  }
  if(full_save){
    cir_verify(&module);
    FILE *f=fe_open_output(full_save);
    if(!air_lto_options_write(f,&cir_options))
      fe_error((SrcLoc){0},"cannot write AIR LTO backend options");
    const char *failure=cir_full_artifact_write(f,&module);
    if(failure)fe_error((SrcLoc){0},"AIR Full LTO cannot write artifact: %s",failure);
    finish(f);
  }
  if(full_executable){
    CirModule *units[AIR_C23_LTO_MAX_UNITS]={&module};
    for(size_t i=0;i<full_units.len;i++){
      const char *path=full_units.data[i];
      FeOptions *per=fe_alloc(sizeof(*per));*per=unit_options;
      Tokens input=fe_pp(path,fe_read(path),per);
      Var *declarations=fe_parse(&input,per);
      if(fe_semantic_failed())return 1;
      CirModule *next=fe_alloc(sizeof(*next));*next=initial;
      fe_lower_cir(next,declarations);cir_verify(next);
      units[i+1]=next;
    }
    cir_verify(&module);
    CirModule merged={0};
    const char *failure=cir_full_merge(&merged,units,1+full_units.len,
                                       full_exec_definition,NULL,NULL);
    if(failure)fe_error((SrcLoc){0},"AIR Full LTO cannot merge: %s",failure);
    cir_verify(&merged);
    finish(cir_compile_air(&merged,&cir_options,out));return 0;
  }
  if(lto){
    cir_verify(&module);
    if(lto_export){
      FILE *f=fe_open_output(out);
      if(thin_export)cir_thin_export(f,&module);else cir_lto_export(f,&module);
      finish(f);return 0;
    }
    cir_lto_import(&module,lto_own,&lto_peers);
  }
  if (dump_cir) {
    cir_verify(&module);
    FILE *f=fe_open_output(out); cir_dump(f,&module); finish(f); return 0;
  }
  finish(cir_compile_air(&module,&cir_options,out));
}
