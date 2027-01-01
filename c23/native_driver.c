/* Native process driver. Only airc23-fe receives C source. The hosted link
 * driver receives ELF inputs; the assembler receives native assembly. */
#define _GNU_SOURCE
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <setjmp.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#ifndef AIR_C23_WASI_HOST
#include <sys/wait.h>
#include <sys/utsname.h>
#endif
#include <unistd.h>

#include "debug_flags.h"
#ifndef AIR_C23_WASI_HOST
#include "e2k_pack.h"
#include "../tools/assemblair/ias.h"
#endif
#include "native_foreign_link.h"
#include "posit_runtime.h"
#include "sanitize_contract.h"
#include "driver_options.h"
#include "../src/abi_profile.c"

#ifndef AIRCC_LIBEXEC_REL
#define AIRCC_LIBEXEC_REL "../libexec/air-c23"
#endif
#ifndef AIR_C23_DEFAULT_INTEGRATED_AS
#define AIR_C23_DEFAULT_INTEGRATED_AS 1
#endif

typedef struct { char **v; size_t n, cap; } Args;
typedef enum { C_SOURCE, C_HEADER, C_PREPROCESSED, ASM_INPUT, ASM_CPP, ELF_INPUT, LINK_OPTION } InputKind;
typedef struct { InputKind kind; const char *path; } Input;
typedef enum { LINK, OBJECT, ASSEMBLY, SYNTAX, PREPROCESS, DEPENDENCIES, DUMP_CIR } Stage;
typedef enum { LTO_OFF, LLVM_LTO_THIN, LLVM_LTO_FULL } LtoMode;
typedef enum {
#define TARGET(arch, ...) TARGET_##arch = AIR_ARCH_##arch,
    C23_TARGETS(TARGET)
#undef TARGET
} TargetKind;
typedef struct {
    Args frontend, assembler_flags, dep_targets;
    Input *inputs;
    size_t count, capacity;
    const char *fe, *assembler, *linker, *runtime, *posit_runtime, *memory_archive, *native_memory_archive, *pgo_archive, *sanitize_archive, *llvm_clang, *llvm_opt;
    const char *output, *standard, *gnuc_version, *schedule, *dep, *depfile, *x64_abi, *tls_model;
    const char *target_triple, *sysroot, *airbc_entry, *pch_load, *self;
#if defined(AIR_ENABLE_REFLECTION) && !defined(AIR_C23_WASI_HOST)
    const char *reflect_output;
#endif
    Stage stage;
    unsigned sanitize,sanitize_recover;bool sanitize_scope;
    LtoMode lto;
    TargetKind target;
    AirAbiProfile abi_profile;
    bool verbose, dry, cir, frame, phony, optimize, sibling_default, sibling_at_level;
    bool scalar_mem2reg, emit_llvm, integrated_as, explicit_integrated_as;
    int unroll_loops, slp; /* -1 unset, 0 off, 1 on */
    bool debug, mode16, march_i386, regparm3, stack_boundary2, basic_opt;
    bool memory_profile, native_memory_profile, pgo_gen, freestanding, nostdinc, explicit_fe, explicit_as, explicit_linker, holyc, jit, wasm_object;
    int sibling_calls, shared_ssa, shared_licm, scoped_mem2reg, global_regalloc;
    bool air_cmov, air_local_slots, air_shared_epilogue, opt_stats;
    int air_cfg_cleanup;
    int indirect_mem2reg, indirect_ssa, label_sched, label_combine, indirect_sccp, indirect_gvn;
    int air_multi_address;
    int air_remat, air_cfg_thread, air_icache_layout, air_fn_layout;
} Options;

#ifndef AIR_C23_WASI_HOST
static const char *tempdir;
static Args scratch;
#endif

static _Noreturn void error(const char *msg, const char *detail) {
    fprintf(stderr, "aircc: error: %s%s%s\n", msg, detail ? ": " : "", detail ? detail : "");
    exit(1);
}
static void *resize(void *p, size_t *cap, size_t count, size_t width) {
    if (count < *cap) return p;
    if (*cap > SIZE_MAX / 2 || (*cap ? *cap * 2 : 16) > SIZE_MAX / width)
        error("argument list too large", NULL);
    *cap = *cap ? *cap * 2 : 16;
    p = realloc(p, *cap * width);
    if (!p) error("out of memory", NULL);
    return p;
}
static void push(Args *a, const char *s) {
    a->v = resize(a->v, &a->cap, a->n + 1, sizeof(*a->v));
    a->v[a->n++] = (char *)s;
    a->v[a->n] = NULL;
}
static void extend(Args *a, const Args *b) {
    for (size_t i = 0; i < b->n; ++i) push(a, b->v[i]);
}
static bool eq(const char *a, const char *b) { return a && b && !strcmp(a,b); }
static bool prefix(const char *a, const char *b) { return !strncmp(a,b,strlen(b)); }
static bool among(const char *s, const char *const *values) {
    for (; *values; ++values) if (eq(s, *values)) return true;
    return false;
}
static const char *env_or(const char *name, const char *fallback) {
    const char *s = getenv(name);
    return s && *s ? s : fallback;
}
static const char *slice(const char *s, size_t n) {
    char *p = malloc(n+1);
    if (!p) error("out of memory", NULL);
    memcpy(p,s,n);
    p[n] = 0;
    return p;
}
static char *cat(const char *a, const char *b) {
    size_t n = strlen(a), m = strlen(b);
    if (m >= SIZE_MAX - n) error("string too large", NULL);
    char *p = malloc(n+m+1);
    if (!p) error("out of memory", NULL);
    memcpy(p,a,n);
    memcpy(p+n,b,m+1);
    return p;
}
static const char *joinpath(const char *a, const char *b) { return cat(cat(a,"/"),b); }
static const char *basename_of(const char *p) {
    const char *last = strrchr(p,'/');
    return last ? last+1 : p;
}
static const char *dirname_of(const char *p) {
    const char *last = strrchr(p,'/');
    return !last ? "." : last == p ? "/" : slice(p,(size_t)(last-p));
}
static const char *with_suffix(const char *p, const char *suffix) {
    const char *name = basename_of(p), *dot = strrchr(name,'.');
    return cat(dot && dot != name ? slice(p,(size_t)(dot-p)) : p,suffix);
}
static const char *artifact(const char *p, const char *suffix) {
    return with_suffix(eq(p,"-") ? "stdin" : basename_of(p),suffix);
}
static const char *absolute(const char *p) {
    if (*p=='/') return p;
    char *cwd = getcwd(NULL,0);
    if (!cwd) error("getcwd",strerror(errno));
    const char *result = joinpath(cwd,p);
    free(cwd);
    return result;
}
static const char *required(const Args *a, size_t *pos, const char *option) {
    if (*pos + 1 >= a->n || !a->v[*pos+1][0]) error("missing argument to option",option);
    return a->v[++*pos];
}
#ifndef AIR_C23_WASI_HOST
static void cleanup(void) {
    if (!tempdir) return;
    for (size_t i=0; i<scratch.n; ++i) unlink(scratch.v[i]);
    rmdir(tempdir);
}
static void ensure_tempdir(void) {
    if (tempdir) return;
    char *path=cat(env_or("TMPDIR","/tmp"),"/aircc-native-XXXXXX");
    tempdir=mkdtemp(path);
    if (!tempdir) error("cannot create temporary directory",strerror(errno));
    if (atexit(cleanup)) error("cannot register temporary cleanup",NULL);
}
static const char *scratch_path(const char *stem, const char *suffix) {
    ensure_tempdir();
    const char *p = joinpath(tempdir,cat(stem,suffix));
    push(&scratch,p);
    return p;
}
#ifdef AIRCC_INPROC_FE
extern int airc23_fe_main(int argc, char **argv);
extern int air_fe_inproc_capture;
extern jmp_buf air_fe_inproc_jmp;
extern char air_fe_inproc_err[512];
static bool pch_requested(const Options *o) {
    return o->pch_load || (o->count==1 && o->inputs[0].kind==C_HEADER);
}
static bool pch_embedded(const Options *o) {
    return pch_requested(o) && !o->explicit_fe && !getenv("AIRC23_FE") &&
           !getenv("AIRCC_FE") && !getenv("AIRCC_NO_INPROC");
}
static bool fe_inproc_allowed(const Options *o) {
    return o->count==1 && !o->dry && !o->verbose && !o->explicit_fe &&
           !(pch_requested(o) && getenv("AIRC23_FE")) &&
           !getenv("AIRCC_FE") && !getenv("AIRCC_NO_INPROC");
}
/* PCHs are bound to their actual frontend image, never a caller-provided
 * version string. An invocation that needs an isolated child (link, multiple
 * inputs, -v, etc.) re-execs the very same embedded image. Do not fork and
 * reuse mutable compiler globals or parent atexit/scratch cleanup handlers. */
static void pch_child_frontend(const Options *o,Args *cmd){
    if(!pch_embedded(o))return;
    Args child={0};push(&child,o->self);push(&child,"--air-internal-pch-frontend");
    for(size_t i=1;i<cmd->n;i++)push(&child,cmd->v[i]);
    free(cmd->v);*cmd=child;
}
#endif
#endif

/* Response files use shell-like quoting but never run a shell. Track inode
 * identity so symlinks and alternate spellings cannot evade the cycle check. */
static void expand(Args *out, const char *arg, struct stat *seen, unsigned depth) {
    if (arg[0]!='@' || !arg[1]) { push(out,arg); return; }
    if (depth == 32) error("response file nesting exceeds 32",arg+1);
    FILE *f = fopen(arg+1,"rb");
    if (!f || fstat(fileno(f),&seen[depth])) error("cannot read response file",arg+1);
    for (unsigned i=0; i<depth; ++i)
        if (seen[i].st_dev==seen[depth].st_dev && seen[i].st_ino==seen[depth].st_ino)
            error("recursive response file",arg+1);
    char *word = NULL;
    size_t n=0, cap=0;
    int quote=0;
    bool started=false;
    for (int c; (c=fgetc(f))!=EOF;) {
        if (!c) error("NUL in response file",arg+1);
        if (!quote && isspace((unsigned char)c)) {
            if (started) expand(out,slice(word ? word : "",n),seen,depth+1);
            n=0; started=false; continue;
        }
        started=true;
        if (!quote && (c=='\'' || c=='"')) { quote=c; continue; }
        if (c==quote) { quote=0; continue; }
        if (c=='\\' && quote!='\'') {
            c=fgetc(f);
            if (c==EOF || !c) error("unfinished escape in response file",arg+1);
            if (quote=='"' && c!='"' && c!='\\') {
                word=resize(word,&cap,n,1); word[n++]='\\';
            }
        }
        word=resize(word,&cap,n,1); word[n++]=(char)c;
    }
    if (ferror(f) || quote) error("unfinished or unreadable response file",arg+1);
    if (started) expand(out,slice(word ? word : "",n),seen,depth+1);
    free(word);
    fclose(f);
}
static const char *make_target(const char *s) {
    size_t m=strlen(s);
    if (m > (SIZE_MAX-1)/2) error("target name too long",NULL);
    char *out=malloc(m*2+1);
    if (!out) error("out of memory",NULL);
    size_t n=0, bs=0;
    for (; *s; ++s) {
        if (*s=='\\') { ++bs; continue; }
        bool special=*s==' ' || *s=='\t' || *s=='#';
        for (size_t i=0; i<(special ? 2*bs+1 : bs); ++i) out[n++]='\\';
        if (*s=='$') out[n++]='$';
        out[n++]=*s; bs=0;
    }
    for (size_t i=0; i<2*bs; ++i) out[n++]='\\';
    out[n]=0;
    return out;
}
static const char *join_args(const Args *a) {
    size_t n=1;
    for (size_t i=0;i<a->n;++i) {
        size_t m=strlen(a->v[i]);
        if (m>=SIZE_MAX-n) error("argument list too large",NULL);
        n+=m+1;
    }
    char *s=malloc(n);
    if (!s) error("out of memory",NULL);
    size_t pos=0;
    for (size_t i=0;i<a->n;++i) {
        if (i) s[pos++]=' ';
        size_t m=strlen(a->v[i]);
        memcpy(s+pos,a->v[i],m); pos+=m;
    }
    s[pos]=0;
    return s;
}
static void add_input(Options *o, InputKind kind, const char *path) {
    o->inputs=resize(o->inputs,&o->capacity,o->count,sizeof(*o->inputs));
    o->inputs[o->count].kind=kind;
    o->inputs[o->count++].path=path;
}
static InputKind source_kind(const char *path, const char *language) {
    if (eq(language,"c")) return C_SOURCE;
    if (eq(language,"c-header")) return C_HEADER;
    if (eq(language,"cpp-output")) return C_PREPROCESSED;
    if (eq(language,"assembler")) return ASM_INPUT;
    if (eq(language,"assembler-with-cpp")) return ASM_CPP;
    if (eq(path,"-")) error("standard input requires -x c or another explicit language",NULL);
    const char *name=basename_of(path), *suffix=strrchr(name,'.');
    if (eq(suffix,".c")) return C_SOURCE;
    if (eq(suffix,".i")) return C_PREPROCESSED;
    if (eq(suffix,".s")) return ASM_INPUT;
    if (eq(suffix,".S")) return ASM_CPP;
    if (eq(suffix,".o") || eq(suffix,".bc") || eq(suffix,".a") || eq(suffix,".so") || strstr(name,".so.")) return ELF_INPUT;
    error("unsupported input type (use -x c for C)",path);
}
static void gnu_profile(Options *o, const char *flag) {
    const char *s=flag+15;
    for (unsigned i=0;;++i) {
        unsigned digits=0;
        while (*s>='0' && *s<='9' && digits<3) { ++s; ++digits; }
        if (!digits || (*s && (*s!='.' || i==2)))
            error("-fgnuc-version expects MAJOR[.MINOR[.PATCH]]",NULL);
        if (!*s) break;
        ++s;
    }
    /* Forward the option rather than expanding it to -D/-U flags so the last
       -fgnuc-version= wins and -fgnuc-version=0 does not clobber user -D. */
    o->gnuc_version=flag;
}
static const char *const frontend_flags[]={
#define FE_X86_FEATURE(key, spelling, parent) "-m" spelling, "-mno-" spelling,
#include "x86_extra_features.def"
#undef FE_X86_FEATURE
    "-dM","-C","-fasm","-fno-asm","-fgnu89-inline","-fno-gnu89-inline","-fshort-wchar","-fno-short-wchar","-fshort-enums","-fno-short-enums","-nostdinc","-ffreestanding","-fhosted",
    "-fsignaling-nans","-fno-signaling-nans","-fmath-errno","-fno-math-errno",
    "-fno-trapping-math","-ftrapping-math",
#define FLAG(name, field, off) "--air-" name, "--no-air-" name,
    C23_FRONTEND_TOGGLES(FLAG)
#undef FLAG
#define SELECT(name, bit) "--air-x64-" name, "--no-air-x64-" name,
    C23_X64_SELECTORS(SELECT)
#undef SELECT
    "--air-icache-switch","--no-air-icache-switch","-fstrict-aliasing",
    "-funsigned-bitfields","-fsigned-bitfields","-fno-unsigned-bitfields","-fno-signed-bitfields",
    "-fPIC","-fpic","-fPIE","-fpie","-fno-PIC","-fno-pic","-fno-PIE","-fno-pie",
    "-mcmodel=small","-mcmodel=kernel","-mgeneral-regs-only","-mno-sse","-msse","-mno-sse2","-msse2",
    "-mcrc32","-mno-crc32","-maes","-mno-aes","-mpclmul","-mno-pclmul",
    "-mbmi","-mno-bmi","-mbmi2","-mno-bmi2","-mfma","-mno-fma",
    "-mlong-double-64","-mlong-double-80",
    "-mno-red-zone","-mred-zone","-mskip-rax-setup","-mno-skip-rax-setup","-mpreferred-stack-boundary=3","-mno-80387","-m80387","-mno-fp-ret-in-387","-mfp-ret-in-387","-mno-mmx","-mmmx","-mno-avx","-mavx","-mno-avx2","-mavx2","-mno-avx512f","-mavx512f",
    "-mno-3dnow","-m3dnow","-mtune=generic","-fasynchronous-unwind-tables","-fno-asynchronous-unwind-tables","-fno-unwind-tables",
    "-fno-delete-null-pointer-checks","-fno-strict-overflow","-fwrapv","-fno-wrapv","-fstrict-flex-arrays=3","-fno-stack-clash-protection","-fno-allow-store-data-races","-ftrivial-auto-var-init=zero","-ftrivial-auto-var-init=uninitialized","-fno-stack-check","-fconserve-stack","-fpeel-loops","-fno-peel-loops","-ftracer","-fno-tracer",
    "-falign-jumps=1","-fno-align-jumps","-falign-loops=1","-fno-align-loops",
    "-falign-labels=1","-fno-align-labels",
    "-falign-functions","-fno-align-functions","-fverbose-asm","-fcommon","-fno-common","-Werror","-Wno-error",
    "-pedantic-errors","-pedantic","-Wpedantic","-Wno-pedantic","-Wc11-c23-compat","-Wno-c11-c23-compat",
    "-Wc11-c2x-compat","-Wno-c11-c2x-compat","-Wc23-c2y-compat","-Wno-c23-c2y-compat","-Wpre-c2y-compat","-Wno-pre-c2y-compat","-fdiagnostics-plain-output","-P","-w","-fsigned-char","-funsigned-char",
    "-Wexpansion-to-defined","-Wno-expansion-to-defined","-Werror=expansion-to-defined","-Wno-error=expansion-to-defined",
    "-Wundef","-Wstrict-prototypes","-Wold-style-definition","-Werror=old-style-definition","-Werror=date-time","-Werror=strict-prototypes","-Wmissing-declarations",
    "-Wmissing-prototypes","-Wvla","-Wunused","-Wreturn-type","-Werror=return-type","-Wimplicit-int","-Werror=implicit-int",
    "-Wmissing-parameter-type","-Werror=missing-parameter-type",
    "-Wimplicit-function-declaration","-Werror=implicit-function-declaration","-Wunused-result","-Wno-unused-result","-Wdeprecated-declarations","-Wno-deprecated-declarations","-Werror=deprecated-declarations","-Wno-error=deprecated-declarations","-Wwrite-strings","-Wno-write-strings",
    "-Wunused-variable","-Wno-unused-variable","-Wunused-parameter","-Wno-unused-parameter",
    "-Wfree-labels","-Werror=free-labels",
    "-Wvarargs","-Wattributes","-Wunused-label","-Wno-unused-label","-Wall","-Wextra","-W","-fno-strict-aliasing",
    "-Woverflow","-Wswitch-outside-range",
    "-fbuiltin","-fno-builtin","-fno-builtin-alloca","-fno-stack-protector","-fcf-protection=none",
    "-ffunction-sections","-fno-function-sections","-fdata-sections","-fno-data-sections",NULL};
static const char *const frontend_params[]={
    "-isystem","-iquote","-include","-I","-D","-U","--embed-dir","--embed-directory",NULL};
static const char *const linker_flags[]={
    "-shared","-static","-static-pie","-pie","-no-pie","-nostdlib","-nodefaultlibs",
    "-nostartfiles","-rdynamic","-s","-r","-static-libgcc","-shared-libgcc",NULL};
static const char *const assembler_flags[]={
    "--version","--noexecstack","-mrelax-relocations=no","-mrelax-relocations=yes",NULL};
static const char *const opt_levels[]={"-O","-O0","-O1","-O2","-O3","-Og","-Os","-Oz",NULL};

static bool host_matches_triple(const char *triple);

static void parse(Options *o, const Args *a) {
    const char *language=NULL;
    bool end=false, exceptions=false;
    const char *ignored_debug=NULL;
    for (size_t i=0;i<a->n;++i) {
        const char *s=a->v[i];
        if (!end && eq(s,"--")) { end=true; continue; }
        if (end || eq(s,"-") || s[0]!='-') { add_input(o,source_kind(s,language),s); continue; }
        if (prefix(s,"--air-fe=")) { o->fe=s+9; o->explicit_fe=true; }
        else if(eq(s,"-fsanitize-address-use-after-scope"))o->sanitize_scope=true;
        else if(eq(s,"-fno-sanitize-address-use-after-scope"))o->sanitize_scope=false;
        else if(eq(s,"-fno-sanitize-recover"))o->sanitize_recover=0;
        else if(eq(s,"-fsanitize-recover"))o->sanitize_recover=AIR_SAN_ADDRESS|AIR_SAN_UNDEFINED;
        else if(prefix(s,"-fsanitize-recover=")||prefix(s,"-fno-sanitize-recover=")){
            bool on=prefix(s,"-fsanitize-recover=");const char *q=strchr(s,'=')+1;
            if(!*q)error("empty sanitizer recovery list",NULL);
            while(*q){const char *e=strchr(q,',');size_t n=e?(size_t)(e-q):strlen(q);unsigned bit=0;
                if(n==3&&!memcmp(q,"all",3))bit=AIR_SAN_ADDRESS|AIR_SAN_UNDEFINED;
                else if(n==7&&!memcmp(q,"address",7))bit=AIR_SAN_ADDRESS;
                else if(n==9&&!memcmp(q,"undefined",9))bit=AIR_SAN_UNDEFINED;
                else error("unsupported sanitizer recovery",q);
                if(on)o->sanitize_recover|=bit;else o->sanitize_recover&=~bit;
                if(!e)break;q=e+1;if(!*q)error("trailing comma in sanitizer recovery list",NULL);
            }
        }
        else if (prefix(s,"-fsanitize=") || prefix(s,"-fno-sanitize=")) {
            bool on=prefix(s,"-fsanitize=");const char *q=s+(on?11:14);
            if(!*q)error("empty sanitizer list",NULL);
            while(*q){const char *e=strchr(q,',');size_t n=e?(size_t)(e-q):strlen(q);unsigned bit=0;
                if(n==7&&!memcmp(q,"address",7))bit=AIR_SAN_ADDRESS;
                else if(n==9&&!memcmp(q,"undefined",9))bit=AIR_SAN_UNDEFINED;
                else if(!on&&n==3&&!memcmp(q,"all",3))bit=AIR_SAN_ADDRESS|AIR_SAN_UNDEFINED;
                else error("unsupported sanitizer",q);
                if(on)o->sanitize|=bit;else o->sanitize&=~bit;
                if(!e)break;q=e+1;if(!*q)error("trailing comma in sanitizer list",NULL);
            }
        }
        else if (prefix(s,"--air-llvm-clang=")) o->llvm_clang=s+17;
        else if (prefix(s,"--air-as=")) { o->assembler=s+9; o->explicit_as=true; }
        else if (prefix(s,"--air-linker=")) { o->linker=s+13; o->explicit_linker=true; }
        else if (prefix(s,"--target=") || eq(s,"-target")) {
            const char *triple=prefix(s,"--target=")?s+9:required(a,&i,s);
            const C23Target *t=c23_target(triple);
            if (!t)
                error("unsupported target triple (supported: x86_64-unknown-linux-gnu, aarch64-linux-gnu, riscv64-linux-gnu, s390x-linux-gnu, e2k-linux-gnu, airbc, wasm32-wasi, wasm64-wasi)",triple);
            o->target_triple=t->triple;
            o->target=(TargetKind)t->arch;
        }
        else if (prefix(s,"--airbc-entry=")) {
            const char *name=s+sizeof("--airbc-entry=")-1;
            if(o->airbc_entry||!*name)error("--airbc-entry expects one nonempty function name",NULL);
            o->airbc_entry=name;
            push(&o->frontend,s);
        }
        else if (prefix(s,"--sysroot=") || eq(s,"--sysroot")) {
            o->sysroot=prefix(s,"--sysroot=")?s+10:required(a,&i,s);
        }
        else if (eq(s,"-fintegrated-as") || eq(s,"-fno-integrated-as")) {
            o->integrated_as=eq(s,"-fintegrated-as");
            o->explicit_integrated_as=true;
        }
        else if (prefix(s,"--air-runtime=")) o->runtime=s+14;
        else if (prefix(s,"--air-schedule=")) {
            o->schedule=s+15;
            if (!eq(o->schedule,"fast") && !eq(o->schedule,"full") && !eq(o->schedule,"egraph"))
                error("--air-schedule expects fast, full or egraph",NULL);
        } else if (eq(s,"--wasm-object"))
            o->wasm_object=true;
#define PARSE_PAIR(name, field, dest, off) \
        else if (eq(s,"--air-" name)) o->field=1; \
        else if (eq(s,"--no-air-" name)) o->field=-1;
#define PARSE_ON(name, field) else if (eq(s,"--air-" name)) o->field=true;
        C23_DRIVER_OPTIONS(PARSE_PAIR, PARSE_ON)
#undef PARSE_PAIR
#undef PARSE_ON
        else if (eq(s,"--air-c-mem2reg") || eq(s,"--no-air-c-mem2reg"))
            o->scalar_mem2reg=eq(s,"--air-c-mem2reg");
        else if (eq(s,"--air-dom-gvn") || eq(s,"--air-simple-pre")) push(&o->frontend,s);
        else if (eq(s,"-c") || eq(s,"-S") || eq(s,"-fsyntax-only") || eq(s,"-E")) {
            Stage next=eq(s,"-c")?OBJECT:eq(s,"-S")?ASSEMBLY:eq(s,"-E")?PREPROCESS:SYNTAX;
            if (next>o->stage) o->stage=next;
        } else if (eq(s,"-dumpbase") || eq(s,"--dumpbase")) {
            /* This names GCC auxiliary/dump outputs, not the primary
             * output. AIR emits no such secondary outputs. The empty
             * string is a valid explicit base (used for multiple inputs). */
            if (i+1==a->n) error("missing argument to option",s);
            ++i;
        } else if (eq(s,"-freflection") || prefix(s,"-freflection=")) {
#if defined(AIR_ENABLE_REFLECTION) && !defined(AIR_C23_WASI_HOST)
            const char *path=prefix(s,"-freflection=")?s+sizeof("-freflection=")-1:"";
            if(o->reflect_output||!*path||eq(path,"-"))
                error("use -freflection=FILE once with a new output file",NULL);
            o->reflect_output=path;
#else
            error("AIR reflection requires a native build with AIR_ENABLE_REFLECTION=ON",s);
#endif
        } else if (eq(s,"-fno-reflection")) {
            /* Reflection is opt-in; the explicit off form is the default and
             * the last switch wins over an earlier -freflection=FILE. */
#if defined(AIR_ENABLE_REFLECTION) && !defined(AIR_C23_WASI_HOST)
            o->reflect_output=NULL;
#endif
        } else if (eq(s,"--emit-cir")) o->cir=true;
        else if (eq(s,"-emit-llvm")) o->emit_llvm=true;
        else if (eq(s,"-###")) o->dry=true;
        else if (eq(s,"-v")) o->verbose=true;
        else if (prefix(s,"-o") && !prefix(s,"-object") && !prefix(s,"-opt"))
            o->output=s[2]?s+2:required(a,&i,s);
        else if (prefix(s,"-x")) {
            language=s[2]?s+2:required(a,&i,s);
            if (eq(language,"none")) language=NULL;
            else if (!eq(language,"c") && !eq(language,"c-header") && !eq(language,"cpp-output") &&
                     !eq(language,"assembler") && !eq(language,"assembler-with-cpp"))
                error("unsupported input language",language);
        } else if (eq(s,"--jit")) {
            o->jit=true;
            push(&o->frontend,s);
        } else if (prefix(s,"-std=")) {
            o->standard=s;
            if (eq(s,"-std=holyc")) o->holyc=true;
        }
        else if (prefix(s,"-fgnuc-version=")) gnu_profile(o,s);
        else if (prefix(s,"-fvisibility=")) {
            const char *mode=s+strlen("-fvisibility=");
            if(!eq(mode,"default")&&!eq(mode,"hidden")&&!eq(mode,"internal")&&!eq(mode,"protected"))
                error("invalid -fvisibility= mode (expected default, hidden, internal or protected)",s);
            push(&o->frontend,s);
        }
        else if (prefix(s,"-mabi=")) {
            o->x64_abi=s;
        }
        else if (prefix(s,"-mtls-model=")) {
            o->tls_model=s;
            push(&o->frontend,s);
        }
        else if (eq(s,"-ansi")) o->standard="-std=c89";
        else if (prefix(s,"-fmacro-prefix-map=")) {
            if (!strchr(s+sizeof("-fmacro-prefix-map=")-1,'=')) error("invalid -fmacro-prefix-map; expected OLD=NEW",s);
            push(&o->frontend,s);
        }
        else if (eq(s,"-fprofile-generate") || prefix(s,"-fprofile-generate=") ||
                 eq(s,"--air-pgo-gen") || prefix(s,"--air-pgo-gen=")) {
            o->pgo_gen=true;
            push(&o->frontend,s);
        }
        else if (prefix(s,"-fprofile-use=") || prefix(s,"--air-pgo-use=")) {
            push(&o->frontend,s);
        }
        else if (among(s,frontend_flags) || prefix(s,"-ffp-contract=") || eq(s,"-Wunused-const-variable") ||
                 prefix(s,"-Wunused-const-variable=") || prefix(s,"-Wno-") || prefix(s,"-falign-functions=") ||
                 prefix(s,"-fmin-function-alignment=") || prefix(s,"-Wframe-larger-than=") ||
                 prefix(s,"--air-fn-layout-align=") || prefix(s,"--air-fn-layout-cold=") ||
                 prefix(s,"--air-x64-icache-align=") || prefix(s,"--air-x64-icache-pad=")) {
            if (eq(s,"-ffreestanding")) o->freestanding=true;
            else if (eq(s,"-fhosted")) o->freestanding=false;
            else if (eq(s,"--air-freestanding-memory")) o->memory_profile=true;
            else if (eq(s,"--no-air-freestanding-memory")) o->memory_profile=false;
            else if (eq(s,"--air-native-bulk-memory-runtime")) o->native_memory_profile=true;
            else if (eq(s,"--no-air-native-bulk-memory-runtime")) o->native_memory_profile=false;
            else if (eq(s,"-nostdinc")) o->nostdinc=true;
            push(&o->frontend,s);
        }
        else if (eq(s,"-include-pch")) {
            if(o->pch_load)error("only one -include-pch is supported",NULL);
            o->pch_load=required(a,&i,s);push(&o->frontend,s);push(&o->frontend,o->pch_load);
        }
        else if (among(s,frontend_params)) { push(&o->frontend,s); push(&o->frontend,required(a,&i,s)); }
        else if (prefix(s,"--embed-dir=") || prefix(s,"--embed-directory=")) {
            const char *p=strchr(s,'=');
            push(&o->frontend,slice(s,(size_t)(p-s))); push(&o->frontend,p+1);
        } else if (prefix(s,"-iquote")) {
            push(&o->frontend,"-iquote"); push(&o->frontend,s+7);
        } else if (prefix(s,"-I") || prefix(s,"-D") || prefix(s,"-U")) {
            push(&o->frontend,slice(s,2)); push(&o->frontend,s+2);
        } else if (prefix(s,"-Wa,")) {
            const char *p=s+4;
            for (;;) {
                const char *comma=strchr(p,',');
                const char *flag=comma?slice(p,(size_t)(comma-p)):p;
                if (!among(flag,assembler_flags)) error("unsupported assembler option",flag);
                push(&o->assembler_flags,flag);
                if (!comma) break;
                p=comma+1;
            }
        } else if (prefix(s,"-Wp,")) {
            const char *p=s+4, *comma=strchr(p,',');
            if (!comma || !comma[1] || strchr(comma+1,',')) error("unsupported preprocessor option",s);
            o->dep=slice(p,(size_t)(comma-p));
            if (!eq(o->dep,"-MD") && !eq(o->dep,"-MMD")) error("unsupported preprocessor option",s);
            o->depfile=comma+1;
        } else if (eq(s,"-M") || eq(s,"-MM") || eq(s,"-MD") || eq(s,"-MMD")) o->dep=s;
        else if (prefix(s,"-MF") || prefix(s,"-MT") || prefix(s,"-MQ")) {
            const char *v=s[3]?s+3:required(a,&i,s);
            if (s[2]=='F') o->depfile=v;
            else push(&o->dep_targets,s[2]=='Q'?make_target(v):v);
        } else if (eq(s,"-MP")) o->phony=true;
        else if (aircc_foreign_linker_option(s) || among(s,linker_flags) || prefix(s,"-Wl,")) add_input(o,LINK_OPTION,s);
        else if (eq(s,"-L") || eq(s,"-l")) add_input(o,LINK_OPTION,cat(s,required(a,&i,s)));
        else if (prefix(s,"-L") || prefix(s,"-l")) add_input(o,LINK_OPTION,s);
        else if (eq(s,"-Xlinker")) { add_input(o,LINK_OPTION,s); add_input(o,LINK_OPTION,required(a,&i,s)); }
        else if (eq(s,"-pthread")) {
            push(&o->frontend,"-D"); push(&o->frontend,"_REENTRANT=1"); add_input(o,LINK_OPTION,s);
        } else if (eq(s,"-fno-omit-frame-pointer") || eq(s,"-fomit-frame-pointer"))
            o->frame=eq(s,"-fno-omit-frame-pointer");
        else if (eq(s,"-foptimize-sibling-calls") || eq(s,"-fno-optimize-sibling-calls"))
            o->sibling_calls=eq(s,"-foptimize-sibling-calls")?1:-1;
        else if (eq(s,"-funroll-loops") || eq(s,"-fno-unroll-loops"))
            o->unroll_loops=eq(s,"-funroll-loops");
        else if (eq(s,"-fslp-vectorize") || eq(s,"-fno-slp-vectorize"))
            o->slp=eq(s,"-fslp-vectorize");
        else if (eq(s,"-finline-small-functions") || eq(s,"-fno-inline-small-functions") || eq(s,"-fno-inline"))
            push(&o->frontend,s);
        else if (prefix(s,"--air-thin-jobs=") || prefix(s,"--air-full-") ||
                 prefix(s,"--air-thin-") || prefix(s,"--air-lto-"))
            error("native AIR LTO is not supported",s);
        else if (eq(s,"-flto") || eq(s,"-flto=thin") || eq(s,"-flto=full") || eq(s,"-fno-lto"))
            o->lto=eq(s,"-fno-lto")?LTO_OFF:eq(s,"-flto=thin")?LLVM_LTO_THIN:LLVM_LTO_FULL;
        else if (among(s,opt_levels) || eq(s,"--air-tier3") || eq(s,"-O3-aggressive")) {
            bool heavy=eq(s,"--air-tier3") || eq(s,"-O3-aggressive");
            o->llvm_opt=heavy?"-O3":s;
            o->optimize=heavy || eq(s,"-O2") || eq(s,"-O3");
            o->basic_opt=eq(s,"-O") || eq(s,"-O1");
            push(&o->frontend,s);
            o->sibling_default=o->optimize || eq(s,"-Os") || eq(s,"-Oz");
            o->sibling_at_level=!eq(s,"-O0") && !eq(s,"-Og");
        }
        else if (eq(s,"-g") || eq(s,"-g0")) o->debug=eq(s,"-g");
        else if (air_c23_ignored_debug_option(s)) {
            if (!ignored_debug) ignored_debug=s;
        } else if (eq(s,"-fexceptions") || eq(s,"-fno-exceptions"))
            exceptions=eq(s,"-fexceptions");
        else if (eq(s,"-m16") || eq(s,"-m64")) o->mode16=eq(s,"-m16");
        else if (eq(s,"-march=i386")) o->march_i386=true;
        else if (prefix(s,"-march=")) { o->march_i386=false; push(&o->frontend,s); }
        else if (eq(s,"-mregparm=3")) o->regparm3=true;
        else if (eq(s,"-mpreferred-stack-boundary=2")) o->stack_boundary2=true;
        /* Native code has neither automatic .ident nor function entry/exit
           instrumentation. Explicit requests to enable hooks still fail. */
        else if (!eq(s,"-pipe") && !eq(s,"-fno-ident") && !eq(s,"-fno-instrument-functions")) error("unsupported option",s);
    }
    if(o->jit||o->holyc) {
        static const char *const native_cross_parent_flags[]={
            "--air-cross-ssa","--no-air-cross-ssa","--air-cross-alloc","--no-air-cross-alloc",
            "--air-cross-simd","--no-air-cross-simd","--air-cross-loop-loans","--no-air-cross-loop-loans",
            "--air-regional-split","--no-air-regional-split",NULL};
        for(size_t fi=0;fi<o->frontend.n;fi++)
            if(among(o->frontend.v[fi],native_cross_parent_flags))
                error("native cross feature switches require native C AOT, not JIT/HolyC",o->frontend.v[fi]);
    }
    if (exceptions) error("exception handling is unsupported", "-fexceptions");
    air_c23_warn_debug_options("aircc",ignored_debug);
    if (!*o->fe || !*o->assembler || !*o->linker || !*o->llvm_clang ||
        (o->runtime && !*o->runtime))
        error("empty tool or runtime path",NULL);
#if !defined(__linux__) || !defined(__x86_64__) || defined(AIR_C23_WASI_HOST)
    if (o->emit_llvm) error("LLVM emission requires a Linux x86-64 host",NULL);
#endif
    if (eq(o->dep,"-M") || eq(o->dep,"-MM")) o->stage=DEPENDENCIES;
    if (o->cir) {
        if (o->stage>ASSEMBLY) error("--emit-cir conflicts with the selected frontend mode",NULL);
        o->stage=DUMP_CIR;
    }
    if(o->airbc_entry&&(o->target!=TARGET_AIRBC||o->stage!=OBJECT))
        error("--airbc-entry requires --target=airbc -c",NULL);
    {
        char abi_err[128]={0};
        const char *abi_spec = o->x64_abi ? o->x64_abi+6 : NULL;
        if (abi_spec && !*abi_spec) error("empty -mabi= value",NULL);
        /* Name the one supported RV64 ABI instead of the generic unknown-preset
           error for the soft-float LP64 spelling. */
        if (o->target == TARGET_RV64 && abi_spec &&
            !strncmp(abi_spec, "lp64", 4) && strncmp(abi_spec, "lp64d", 5))
            error("RV64 target only supports -mabi=lp64d", o->x64_abi);
        if (air_abi_profile_parse(abi_spec, (AirAbiArch)o->target, o->holyc?1:0,
                                  &o->abi_profile, abi_err, sizeof(abi_err)) != 0) {
            error(abi_err[0]?abi_err:"invalid -mabi= specification", o->x64_abi);
        }
        /* Real HolyC JIT is dispatched separately. This path emits native
           C, so even a late -std=holyc must not bypass its ABI checks.
           key=value overrides turn the preset into AIR_ABI_CUSTOM, which
           the C target checks reject; they are a library-client feature. */
        if (o->x64_abi && o->target == TARGET_X86_64 &&
            o->abi_profile.preset != AIR_ABI_SYSV && o->abi_profile.preset != AIR_ABI_MS)
            error("-mabi= expects sysv or ms", o->x64_abi);
        if (o->tls_model && air_tls_model_parse(o->tls_model+12, &o->abi_profile.tls_model) != 0) {
            error("invalid -mtls-model= specification", o->tls_model);
        }
        air_abi_push_profile(&o->abi_profile);
    }
    if (o->target == TARGET_RV64 && o->x64_abi) {
        if (o->abi_profile.preset != AIR_ABI_LP64D)
            error("RV64 target only supports -mabi=lp64d",o->x64_abi);
        o->x64_abi=NULL; /* LP64D is the sole RV64 ABI; do not forward x86 -mabi= to frontend */
    } else if (o->target == TARGET_AARCH64 && o->x64_abi) {
        if (o->abi_profile.preset != AIR_ABI_AAPCS64)
            error("unsupported -mabi= option for AArch64",o->x64_abi);
        o->x64_abi=NULL;
    } else if (o->target == TARGET_E2K && o->x64_abi) {
        if (o->abi_profile.arch != AIR_ARCH_E2K)
            error("unsupported -mabi= option for E2K",o->x64_abi);
        o->x64_abi=NULL;
    } else if (o->target == TARGET_S390X && o->x64_abi) {
        if (o->abi_profile.arch != AIR_ARCH_S390X)
            error("unsupported -mabi= option for s390x",o->x64_abi);
        o->x64_abi=NULL;
    } else if (o->x64_abi && o->abi_profile.arch != (AirAbiArch)o->target) {
        error("unsupported -mabi= option for this target",o->x64_abi);
    }
    if(o->memory_profile||o->native_memory_profile){
#ifdef AIR_C23_WASI_HOST
        error(o->native_memory_profile?"private native bulk runtime is not packaged with WASI-hosted aircc":
              "--air-freestanding-memory is not packaged with WASI-hosted aircc",NULL);
#endif
        bool no_sse=false,no_sse2=false,kernel=false;
        for(size_t j=0;j<o->frontend.n;j++){
            const char *v=o->frontend.v[j];
            if(eq(v,"-mno-sse")||eq(v,"-mgeneral-regs-only"))no_sse=true;
            if(eq(v,"-msse"))no_sse=false;
            if(eq(v,"-mno-sse2")||eq(v,"-mgeneral-regs-only"))no_sse2=true;
            if(eq(v,"-msse2")){no_sse=false;no_sse2=false;}
            if(eq(v,"-mcmodel=kernel"))kernel=true;
            else if(eq(v,"-mcmodel=small"))kernel=false;
        }
        if((o->memory_profile&&!o->freestanding)||o->target!=TARGET_X86_64||o->mode16||
           (o->x64_abi&&!eq(o->x64_abi,"-mabi=sysv"))||o->holyc||o->jit||
           o->emit_llvm||o->lto!=LTO_OFF||kernel||no_sse||no_sse2)
            error(o->native_memory_profile?"--air-native-bulk-memory-runtime requires native Linux x86-64 SysV userspace with SSE2":
                "--air-freestanding-memory requires -ffreestanding native Linux x86-64 SysV userspace with SSE2",NULL);
        if(o->memory_profile&&o->native_memory_profile)
            error("choose either the strict freestanding memory profile or the private bulk runtime",NULL);
    }
    if(o->mode16 && o->x64_abi) error("-mabi= requires the x86-64 C target",NULL);
    if (o->mode16) {
        for (size_t j=0;j<o->count;++j) {
            InputKind k=o->inputs[j].kind;
            if(k!=ASM_CPP && k!=ASM_INPUT)
                error("-m16 requires assembly-only input",o->inputs[j].path);
        }
    }
    if(o->mode16 && o->stage==LINK) error("-m16 hosted linking is not supported",NULL);
    /* These C backend options do not change assembler code or macro
       expansion (except the explicitly modeled i386 tune metadata). */
    if((o->march_i386||o->regparm3||o->stack_boundary2)&&!o->mode16)
        error("i386 tuning, regparm and boundary=2 require assembler-only -m16",NULL);
    /* The native frontend and linker use host paths; only cross targets
       consume --sysroot. Reject it instead of silently ignoring it. */
    if (o->sysroot && o->target == TARGET_X86_64)
        error("--sysroot is only supported for cross targets", o->sysroot);
    if (o->target != TARGET_X86_64) {
        const char *tname=c23_targets[o->target].name;
        /* Cross targets fail closed on unsupported modes and never inherit
           host x86-64 headers, assembler, linker, or runtime archives. */
        if (o->lto!=LTO_OFF && o->stage<=ASSEMBLY)
            error("LTO is not supported for this target",tname);
        if (o->emit_llvm) error("-emit-llvm is not supported for this target",tname);
        if (o->integrated_as && o->target != TARGET_AARCH64 && o->target != TARGET_RV64) {
            if (o->explicit_integrated_as)
                error("-fintegrated-as is not supported for this target",tname);
            /* Other cross targets keep their external assembler. */
            o->integrated_as=false;
        }
        if (o->debug) error("DWARF debug emission (-g) is not yet supported for this target",tname);
        if (o->mode16 || (o->x64_abi && o->abi_profile.arch != (AirAbiArch)o->target))
            error("x86-specific mode/ABI option is not supported for this target",tname);
        if (!o->explicit_as) {
            o->assembler =
                o->target == TARGET_RV64 ? "riscv64-linux-gnu-as" :
                o->target == TARGET_S390X ? "s390x-linux-gnu-as" :
                o->target == TARGET_E2K ? "e2k-linux-gnu-as" :
                o->target == TARGET_WASM32 || o->target == TARGET_WASM64 ? "wasm-as" :
                o->target == TARGET_AIRBC ? "airbc-as" : "aarch64-linux-gnu-as";
        }
        if (!o->explicit_linker) {
            o->linker =
                o->target == TARGET_RV64 ? "riscv64-linux-gnu-gcc" :
                o->target == TARGET_S390X ? "s390x-linux-gnu-gcc" :
                o->target == TARGET_E2K ? "e2k-linux-gnu-gcc" :
                o->target == TARGET_WASM32 || o->target == TARGET_WASM64 ? "wasm-ld" :
                o->target == TARGET_AIRBC ? "airbc-ld" : "aarch64-linux-gnu-gcc";
        }
        push(&o->frontend,cat("--target=",o->target_triple));
        if (o->sysroot) push(&o->frontend,cat("--sysroot=",o->sysroot));
        /* A native target uses the host's own /usr/include layout even when
           no explicit sysroot was given (the frontend also probes the
           multiarch dirs only under a sysroot). */
        else if (host_matches_triple(o->target_triple)) push(&o->frontend,"--sysroot=/");
    }
    if(o->sibling_at_level)push(&o->frontend,"--prune-orphan-statics");
    if(o->optimize || o->basic_opt){
        push(&o->frontend,"--optimize-switches");
        push(&o->frontend,"--forward-local-stores");
        push(&o->frontend,"--prefer-c-fallthrough");
    }
    if(o->unroll_loops==0)push(&o->frontend,"-fno-unroll-loops");
    else if(o->unroll_loops>0)push(&o->frontend,"-funroll-loops");
    if(o->slp==0)push(&o->frontend,"-fno-slp-vectorize");
    else if(o->slp>0)push(&o->frontend,"-fslp-vectorize");
    if(o->scalar_mem2reg&&o->optimize)push(&o->frontend,"--air-c-mem2reg");
    if(o->shared_ssa>0&&!o->basic_opt&&!o->optimize)
        error("--air-global-ssa requires -O1, -O2 or -O3",NULL);
    if(o->shared_licm>0&&!o->optimize)error("--air-licm requires -O2 or -O3",NULL);
#define FORWARD_PAIR(name, field, dest, off) \
    if(o->field) push(&o->frontend,o->field>0?"--air-" name:"--no-air-" name);
#define FORWARD_ON(name, field) if(o->field) push(&o->frontend,"--air-" name);
    C23_DRIVER_OPTIONS(FORWARD_PAIR, FORWARD_ON)
#undef FORWARD_PAIR
#undef FORWARD_ON
    if (!o->schedule) o->schedule=o->optimize?"egraph":"fast";
    if(o->sibling_calls>0 ||
       (o->sibling_at_level && !o->sibling_calls && o->sibling_default))
        push(&o->frontend,"-foptimize-sibling-calls");
    /* Native x64 uses Assemblair consistently. Merely configuring the
       external assembler must not silently switch native inline measurement,
       placement proof or final object generation to it. Explicit
       -fno-integrated-as remains a compatibility/oracle mode; -m16 and
       other ISAs retain their distinct existing policies. */
    if ((o->target!=TARGET_X86_64 || o->mode16) && !o->explicit_integrated_as &&
        (o->mode16 || o->explicit_as || o->assembler_flags.n)) {
        o->integrated_as=false;
    }
}

static void print_command(const Args *cmd) {
    for (size_t i=0;i<cmd->n;++i) {
        const char *s=cmd->v[i];
        if (i) fputc(' ',stderr);
        bool quote=!s[0] || strspn(s,"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_@%+=:,./-")!=strlen(s);
        if (quote) fputc('\'',stderr);
        for (; *s; ++s) {
            if (quote && *s=='\'') fputs("'\\''",stderr);
            else fputc(*s,stderr);
        }
        if (quote) fputc('\'',stderr);
    }
    fputc('\n',stderr);
}
#ifndef AIR_C23_WASI_HOST
static void run(const Options *o, const Args *cmd) {
    if (o->dry || o->verbose) print_command(cmd);
    if (o->dry) return;
    pid_t pid=fork();
    if (pid<0) error("fork",strerror(errno));
    if (!pid) {
        execvp(cmd->v[0],cmd->v);
        fprintf(stderr,"aircc: error: cannot run %s: %s\n",cmd->v[0],strerror(errno));
        _exit(127);
    }
    int status;
    while (waitpid(pid,&status,0)<0) if (errno!=EINTR) error("waitpid",strerror(errno));
    if (WIFEXITED(status)) {
        int code=WEXITSTATUS(status);
        if (code) exit(code);
    } else if (WIFSIGNALED(status)) exit(128+WTERMSIG(status));
    else error("unexpected subprocess state",cmd->v[0]);
}
/* Like run(), but returns the child's status so the caller can fall back.
 * Standard error is captured instead of printed: a rejected attempt must not
 * look like a compiler diagnostic when the retry succeeds. */
static int run_capture(const Options *o, const Args *cmd, char **diagnostic, const char **complete_log) {
    *diagnostic=NULL;*complete_log=NULL;
    if (o->dry || o->verbose) print_command(cmd);
    if (o->dry) return 0;
    /* The default single-TU route can reach this external frontend before
       any other scratch path exists (e.g. -v or AIRCC_NO_INPROC). Lazily
       create the directory and register the diagnostic file for cleanup. */
    const char *log=scratch_path("child-stderr",".log");
    int fd=open(log,O_WRONLY|O_CREAT|O_TRUNC,0600);
    if (fd<0) error("cannot create diagnostic capture",strerror(errno));
    pid_t pid=fork();
    if (pid<0) error("fork",strerror(errno));
    if (!pid) {
        if (dup2(fd,STDERR_FILENO)<0) _exit(127);
        close(fd);
        execvp(cmd->v[0],cmd->v);
        fprintf(stderr,"aircc: error: cannot run %s: %s\n",cmd->v[0],strerror(errno));
        _exit(127);
    }
    close(fd);
    int status;
    while (waitpid(pid,&status,0)<0) if (errno!=EINTR) error("waitpid",strerror(errno));
    int code;
    if (WIFEXITED(status)) code=WEXITSTATUS(status);
    else if (WIFSIGNALED(status)) code=128+WTERMSIG(status);
    else error("unexpected subprocess state",cmd->v[0]);
    /* Keep a short prefix only for classifying a retry, never as the
       user's diagnostics. The complete file is streamed on the final path. */
    *complete_log=log;
    if(!code)return code;
    FILE *f=fopen(log,"rb");
    if (f) {
        char text[4096];size_t n=fread(text,1,sizeof text-1,f);text[n]=0;
        fclose(f);
        while (n && (text[n-1]=='\n' || text[n-1]=='\r')) text[--n]=0;
        if (n) *diagnostic=cat("",text);
    }
    return code;
}
static void finish_capture(const char *log,bool emit){
    if(!log)return;
    if(emit){
        FILE *f=fopen(log,"rb");if(!f)error("cannot read frontend diagnostics",log);
        char buf[8192];size_t n;
        while((n=fread(buf,1,sizeof buf,f))!=0)
            if(fwrite(buf,1,n,stderr)!=n)error("cannot replay frontend diagnostics",NULL);
        if(ferror(f))error("cannot read frontend diagnostics",log);
        fclose(f);
    }
    unlink(log);
}
static const char *prebuilt(const Options *o, const char *arg, bool *bitcode) {
    const char *path=absolute(arg);
    /* Wasm objects are not ELF; wasm-ld validates them. */
    if ((o->target==TARGET_WASM64||o->target==TARGET_WASM32)&&o->wasm_object) return path;
    FILE *f=fopen(path,"rb");
    if (!f) error("cannot read link input",path);
    unsigned char h[52];
    size_t n=fread(h,1,sizeof(h),f);
    fclose(f);
    if (bitcode) {
        *bitcode=aircc_bitcode_magic(h,n);
        if (*bitcode) return path; /* the selected linker checks the IR and target */
        if (eq(strrchr(basename_of(path),'.'),".bc"))
            error("expected LLVM bitcode in .bc link input",path);
    }
    if (n>=8 && (!memcmp(h,"!<arch>\n",8) || !memcmp(h,"!<thin>\n",8))) return path;
    uint16_t want_machine = o->target == TARGET_RV64 ? 243 :
                            o->target == TARGET_AARCH64 ? 183 : 62;
    if (n>=20 && !memcmp(h,"\177ELF\2\1",6) &&
        (h[16]==1 || h[16]==3) && !h[17]) {
        uint16_t machine = (uint16_t)h[18] | ((uint16_t)h[19] << 8);
        if (machine == want_machine) {
            if (o->target == TARGET_RV64 && n >= 52) {
                uint32_t e_flags = (uint32_t)h[48] | ((uint32_t)h[49] << 8) |
                                   ((uint32_t)h[50] << 16) | ((uint32_t)h[51] << 24);
                /* EF_RISCV_FLOAT_ABI mask is 0x6; EF_RISCV_FLOAT_ABI_DOUBLE is 0x4. */
                if ((e_flags & 0x6u) != 0x4u)
                    error("RV64 ELF input does not use the LP64D double-float ABI", path);
            }
            return path;
        }
    }
    const char *expected = o->target == TARGET_RV64
        ? "not a Linux RV64 LP64D ELF object, shared object, or archive"
        : o->target == TARGET_AARCH64
        ? "not a Linux AArch64 ELF object, shared object, or archive"
        : "not a Linux x86-64 ELF object, shared object, or archive";
    error(expected,path);
}
static void publish(const char *src, const char *dst) {
    bool to_stdout=eq(dst,"-");
    if (!to_stdout) {
        struct stat a,b;
        if (!stat(src,&a) && !stat(dst,&b) && a.st_ino==b.st_ino && a.st_dev==b.st_dev)
            return;
    }
    FILE *in=fopen(src,"rb");
    if (!in) error("cannot read temporary output",src);
    FILE *out=to_stdout?stdout:fopen(dst,"wb");
    if (!out) error("cannot open output",dst);
    unsigned char buf[16384];
    size_t n;
    while ((n=fread(buf,1,sizeof(buf),in))!=0)
        if (fwrite(buf,1,n,out)!=n) error("write failed",dst);
    if (ferror(in)) error("read failed",src);
    fclose(in);
    if ((to_stdout?fflush(out):fclose(out))) error("write failed",dst);
}
#if defined(AIR_ENABLE_REFLECTION)
/* Attach the encoded registry to the object the assembler just produced so
 * airdb can read .air.reflect from a real compiled object, not only from a
 * manually attached sidecar.  objcopy ships with the assembler toolchain. */
static void embed_reflection(const Options *o, const char *src, const char *dst) {
    Args cmd={0};
    push(&cmd,"objcopy");
    push(&cmd,"--add-section");
    push(&cmd,cat(".air.reflect=",src));
    push(&cmd,dst);
    run(o,&cmd);
    free(cmd.v);
}
/* The frontend's artifact is private scratch. Commit a complete sidecar
 * only after successful assembly and primary output, without clobbering
 * an old artifact or aliasing that output (even through another spelling). */
static void publish_reflection(const char *src, const char *dst) {
    FILE *in=fopen(src,"rb");
    if(!in) error("cannot read temporary AIR reflection output",src);
    const char *template=cat(dst,".tmp.XXXXXX");
    int fd=mkstemp((char *)template);
    if(fd<0) error("cannot create temporary AIR reflection output",dst);
    push(&scratch,template);
    FILE *out=fdopen(fd,"wb");
    if(!out) error("cannot open temporary AIR reflection output",dst);
    char buf[16384];
    size_t n;
    while ((n=fread(buf,1,sizeof buf,in))!=0)
        if(fwrite(buf,1,n,out)!=n) error("cannot write AIR reflection output",dst);
    if(ferror(in)) error("cannot read AIR reflection output",src);
    fclose(in);
    if(fclose(out)) error("cannot write AIR reflection output",dst);
    if(link(template,dst)) error("cannot publish new AIR reflection output",dst);
}
#endif
static Args frontend_args(const Options *o, const Args *deps, const char *mode,
                          const char *destination, const char *source) {
    Args cmd={0};
    push(&cmd,o->fe);
    if (o->standard) push(&cmd,o->standard);
    if (o->gnuc_version) push(&cmd,o->gnuc_version);
    if (o->x64_abi) push(&cmd,o->x64_abi);
    extend(&cmd,&o->frontend);
    if(o->sanitize&AIR_SAN_ADDRESS){push(&cmd,"--air-sanitize-address");if(o->sanitize_scope)push(&cmd,"--air-sanitize-scope");}
    if(o->sanitize&AIR_SAN_UNDEFINED)push(&cmd,"--air-sanitize-undefined");
    if((o->sanitize&o->sanitize_recover)&AIR_SAN_ADDRESS)push(&cmd,"--air-sanitize-recover-address");
    if((o->sanitize&o->sanitize_recover)&AIR_SAN_UNDEFINED)push(&cmd,"--air-sanitize-recover-undefined");
    extend(&cmd,deps);
    /* Native definitions in a plain executable link cannot be preempted.
       Unknown linker controls (including -shared, -r, scripts and --wrap)
       deliberately keep the ordinary PIC symbol-binding policy. */
    if(o->stage==LINK&&(eq(mode,"--emit-air-asm")||eq(mode,"--emit-air-obj"))){
        bool bound=true;
        for(size_t j=0;j<o->count;j++)if(o->inputs[j].kind!=C_SOURCE&&o->inputs[j].kind!=C_PREPROCESSED)bound=false;
        if(bound)push(&cmd,"--air-executable-bindings");
    }
    if (mode) push(&cmd,mode);
    if (eq(mode,"--emit-air-asm") || eq(mode,"--emit-air-obj")) {
        push(&cmd,cat("--air-schedule=",o->schedule));
        if(o->debug)push(&cmd,"-g");
        if (o->frame) push(&cmd,"-fno-omit-frame-pointer");
    }
    push(&cmd,"-o"); push(&cmd,destination); push(&cmd,source);
    return cmd;
}
static void frontend(const Options *o, const Args *deps, const char *mode,
                     const char *destination, const char *source) {
    Args cmd=frontend_args(o,deps,mode,destination,source);
#ifdef AIRCC_INPROC_FE
    if (fe_inproc_allowed(o) && o->stage!=LINK) {
        int code=airc23_fe_main((int)cmd.n,cmd.v);
        free(cmd.v);
        if (code) exit(code);
        return;
    }
    pch_child_frontend(o,&cmd);
#endif
    run(o,&cmd);
    free(cmd.v);
}
/* The frontend's single-process AIR + integrated-assembler object path.
 * Returns false with a captured diagnostic when the input is outside the
 * assembler's subset, so the caller can retry as textual assembly. */
static bool frontend_object(const Options *o, const Args *deps,
                            const char *destination, const char *source,
                            char **diagnostic) {
    Args cmd=frontend_args(o,deps,"--emit-air-obj",destination,source);
    int code;const char *complete_log=NULL;
#ifdef AIRCC_INPROC_FE
    if (fe_inproc_allowed(o) && o->stage==OBJECT) {
        air_fe_inproc_capture=1;
        air_fe_inproc_err[0]=0;
        if (setjmp(air_fe_inproc_jmp)==0) {
            code=airc23_fe_main((int)cmd.n,cmd.v);
        } else {
            code=1;
            *diagnostic=strdup(air_fe_inproc_err);
        }
        air_fe_inproc_capture=0;
    } else {
        pch_child_frontend(o,&cmd);
        code=run_capture(o,&cmd,diagnostic,&complete_log);
    }
#else
    code=run_capture(o,&cmd,diagnostic,&complete_log);
#endif
    free(cmd.v);
    if (!code) {
        finish_capture(complete_log,true);
        if (*diagnostic) { fprintf(stderr,"%s\n",*diagnostic); free(*diagnostic); *diagnostic=NULL; }
        return true;
    }
    /* Only an assembler-subset rejection is retryable. A C diagnostic is
       reported once, exactly as the textual path would report it. */
    bool unsupported=*diagnostic&&
        (strstr(*diagnostic,"unsupported by the integrated assembler")||
         strstr(*diagnostic,"internal assembler rejected inline statement")||
         strstr(*diagnostic,"relocations in measured inline assembler code")||
         strstr(*diagnostic,"final inline assembler changed its measured instruction span")||
         strstr(*diagnostic,"final inline assembler starts at a different alignment phase")||
         strstr(*diagnostic,"unsupported instruction")||
         strstr(*diagnostic,"unsupported assembler directive"));
    if (code==1&&unsupported&&!o->explicit_integrated_as && o->target!=TARGET_X86_64) {
        finish_capture(complete_log,false);return false;
    }
    if(complete_log){
        finish_capture(complete_log,true);free(*diagnostic);*diagnostic=NULL;
    }
    if (*diagnostic) { fprintf(stderr,"%s\n",*diagnostic); free(*diagnostic); *diagnostic=NULL; }
    exit(code);
}
static bool no_default_runtime(const char *option) {
    const char *const modes[]={"-nostdlib","-nodefaultlibs","-r","--relocatable",NULL};
    if (among(option,modes)) return true;
    if (!prefix(option,"-Wl,")) return false;
    /* Forwarded linker flags can request a relocatable/explicit-runtime
       link just as direct driver switches can. */
    for (const char *p=option+4;;) {
        size_t n=strcspn(p,",");
        for (const char *const *m=modes;*m;++m)
            if (strlen(*m)==n&&!memcmp(p,*m,n)) return true;
        if (!p[n]) return false;
        p+=n+1;
    }
}
static bool tool_on_path(const char *prog) {
    if (!prog || !*prog) return false;
    if (strchr(prog,'/')) return access(prog,X_OK)==0;
    const char *path=getenv("PATH");
    if (!path) return false;
    size_t plen=strlen(prog);
    for (const char *p=path;;) {
        const char *sep=strchr(p,':');
        size_t dlen=sep?(size_t)(sep-p):strlen(p);
        char *cand=malloc(dlen+plen+2);
        if (!cand) error("out of memory",NULL);
        if (dlen) { memcpy(cand,p,dlen); cand[dlen]='/'; memcpy(cand+dlen+1,prog,plen+1); }
        else memcpy(cand,prog,plen+1);
        bool ok=access(cand,X_OK)==0;
        free(cand);
        if (ok) return true;
        if (!sep) return false;
        p=sep+1;
    }
}
static bool probe_sysroot_file(const char *root, const char *rel) {
    char *p=cat(root,rel);
    bool ok=access(p,R_OK)==0;
    free(p);
    return ok;
}
static bool has_hosted_headers(const char *root, const char *triple) {
    char *arch=cat(cat("/usr/include/",triple),"/stdio.h");
    bool ok=probe_sysroot_file(root,arch) ||
            probe_sysroot_file(root,"/usr/include/stdio.h") ||
            probe_sysroot_file(root,"/include/stdio.h");
    free(arch);
    return ok;
}
static bool has_hosted_crt(const char *root, const char *triple, bool shared_lib) {
    const char *crt=shared_lib?"crti.o":"crt1.o";
    const char *dirs[]={"/usr/lib/","/usr/lib64/","/usr/lib/","/lib/","/lib64/","/lib/"};
    for (size_t i=0;i<6;++i) {
        char *rel=(i==0||i==3)?cat(cat(cat(dirs[i],triple),"/"),crt):cat(dirs[i],crt);
        bool ok=probe_sysroot_file(root,rel);
        free(rel);
        if (ok) return true;
    }
    return false;
}
/* True when the target triple names the machine we are running on, so the
   native /usr/include and /usr/lib/<triple> are the target's own system. */
static bool host_matches_triple(const char *triple) {
    struct utsname u;
    if (!triple || uname(&u) != 0) return false;
    size_t n = strcspn(triple, "-");
    if (n == strlen(u.machine) && !strncmp(triple, u.machine, n)) return true;
    if (!strcmp(u.machine, "aarch64") && n == 5 && !strncmp(triple, "arm64", 5)) return true;
    return false;
}
static void validate_cross_contract(const Options *o, bool linking) {
    if (o->target==TARGET_X86_64 || o->dry) return;
    bool has_c=false, hosted_link=linking, shared_lib=false;
    for (size_t i=0;i<o->count;++i) {
        InputKind k=o->inputs[i].kind;
        const char *p=o->inputs[i].path;
        if (k==C_SOURCE || k==C_PREPROCESSED || k==ASM_CPP) has_c=true;
        if (k==LINK_OPTION) {
            if (no_default_runtime(p) || eq(p,"-nostartfiles")) hosted_link=false;
            if (eq(p,"-shared")) shared_lib=true;
        }
    }
    if (o->sysroot && access(o->sysroot,R_OK)!=0)
        error("target sysroot does not exist",o->sysroot);
    if (!o->freestanding) {
        bool need_headers=has_c && !o->nostdinc;
        bool need_crt=hosted_link;
        if (o->sysroot) {
            if (need_headers && !has_hosted_headers(o->sysroot,o->target_triple))
                error("hosted target sysroot is missing C headers (stdio.h); provide a valid --sysroot or pass -ffreestanding",o->sysroot);
            if (need_crt && !has_hosted_crt(o->sysroot,o->target_triple,shared_lib))
                error("hosted target sysroot is missing CRT startup objects; provide a valid --sysroot or pass -ffreestanding -nostdlib",o->sysroot);
        } else {
            char *defroot=cat("/usr/",o->target_triple);
            char *multi_hdr=cat(cat("/usr/include/",o->target_triple),"/stdio.h");
            bool native=host_matches_triple(o->target_triple);
            bool ok_hdr=!need_headers || has_hosted_headers(defroot,o->target_triple) || access(multi_hdr,R_OK)==0 ||
                        (native && has_hosted_headers("",o->target_triple));
            bool ok_crt=!need_crt || has_hosted_crt(defroot,o->target_triple,shared_lib) ||
                        (native && has_hosted_crt("",o->target_triple,shared_lib));
            free(defroot);
            free(multi_hdr);
            if (!ok_hdr || !ok_crt)
                error("hosted cross-target mode requires a target sysroot (--sysroot=<path> or /usr/<triple>) or -ffreestanding",o->target_triple);
        }
    }
    if (linking && o->target!=TARGET_WASM64 && !tool_on_path(o->linker))
        error("cross-target linker driver not found in PATH (install it or pass --air-linker=)",o->linker);
}
static void add_deps(const Options *o, Args *args, const char *raw, const char *output) {
    if (!o->dep) return;
    push(args,o->dep);
    const char *obj=artifact(raw,".o");
    const char *target=o->dep_targets.n?join_args(&o->dep_targets):NULL;
    if (eq(o->dep,"-MD") || eq(o->dep,"-MMD")) {
        const char *named=o->stage!=LINK && !eq(output,"-")?output:obj;
        if (o->stage==LINK && o->output)
            named=joinpath(dirname_of(o->output),cat(cat(basename_of(o->output),"-"),obj));
        push(args,"-MF"); push(args,o->depfile?o->depfile:with_suffix(named,".d"));
        if (!target) target=make_target(named);
    } else if (!target) target=make_target(obj);
    push(args,"-MT"); push(args,target);
    if (o->phony) push(args,"-MP");
}
static int assemble_internal(const Options *o, const char *input, const char *output,
                             const char *source_name, char *reason, size_t reason_cap) {
    if (o->verbose || o->dry)
        fprintf(stderr, "aircc (integrated assembler): %s -> %s\n", input, output);
    if (o->dry) return 0;
    if (reason_cap) *reason=0;
    FILE *in=eq(input,"-")?stdin:fopen(input,"rb");
    if (!in) error("cannot read assembly input",input);
    FILE *out=fopen(output,"wb");
    if (!out) error("cannot create assembler object",output);
    unsigned ias_flags =
        o->target == TARGET_AARCH64 ? AIR_IAS_TARGET_AARCH64
        : o->target == TARGET_RV64 ? AIR_IAS_TARGET_RV64 : 0;
    if(o->target==TARGET_X86_64){
        if(o->debug)ias_flags|=AIR_IAS_RAW_DEBUG;
        for(size_t j=0;j<o->assembler_flags.n;++j)
            if(eq(o->assembler_flags.v[j],"--noexecstack"))ias_flags|=AIR_IAS_NOEXECSTACK;
    }
    int status=air_ias_assemble(in,out,source_name,ias_flags,reason,reason_cap);
    if (in!=stdin) fclose(in);
    int flush=fclose(out);
    if (!status && flush) status=-1;
    return status;
}
static void assemble_external(const Options *o,InputKind kind,
                              const char *assembly,const char *object) {
    Args cmd={0};
    push(&cmd,o->assembler);
    if(o->debug&&(kind==ASM_INPUT||kind==ASM_CPP))push(&cmd,"--gdwarf-5");
    if(o->target==TARGET_X86_64) push(&cmd,o->mode16?"--32":"--64");
    else if(o->target==TARGET_RV64) { push(&cmd,"-march=rv64gc"); push(&cmd,"-mabi=lp64d"); }
    extend(&cmd,&o->assembler_flags);
    push(&cmd,"-o");push(&cmd,object);push(&cmd,assembly);
    run(o,&cmd);free(cmd.v);
}
/* Dispatch AIR native assembly without conflating it with LLVM emission. */
static void assemble_native(const Options *o,InputKind kind,
                            const char *assembly,const char *object,const char *source_name) {
    if(o->integrated_as) {
        char reason[512]={0};
        int status=assemble_internal(o,assembly,object,source_name,reason,sizeof reason);
        if(!status) return;
        if(status<0||o->explicit_integrated_as||o->target==TARGET_X86_64)
            error(status==1?"unsupported by the integrated assembler":
                  "integrated assembly failed",*reason?reason:assembly);
        /* The integrated assembler deliberately reports constructs outside
           its subset instead of approximating them. GNU as remains the
           compatibility path for those constructs. */
        fprintf(stderr,"aircc: warning: integrated assembler cannot assemble %s; "
                       "falling back to %s\n",*reason?reason:assembly,o->assembler);
    }
    assemble_external(o,kind,assembly,object);
}

static void check_llvm(const Options *o) {
    if(o->holyc||o->jit||o->freestanding||o->tls_model||
       o->pgo_gen||o->opt_stats)
        error("AIR LLVM requires hosted SysV C without native backend controls",NULL);
    /* Native assembler selection is irrelevant: LLVM uses neither assembler
       route. Preserve the existing IR-only Clang assembly contract. */
    if (o->stage!=ASSEMBLY && o->stage!=OBJECT)
        error("-emit-llvm requires -S (LLVM IR) or -c (LLVM bitcode)",NULL);
    if (o->stage==ASSEMBLY&&o->lto)
        error("LLVM LTO needs bitcode output (-emit-llvm -c), not textual -S output",NULL);
    if (o->dep||o->debug||o->frame||o->mode16||o->assembler_flags.n||
        o->runtime||(o->x64_abi&&!eq(o->x64_abi,"-mabi=sysv")))
        error("LLVM emission requires hosted x86-64 SysV C without native backend options",NULL);
    for(size_t i=0;i<o->count;++i)
        if(o->inputs[i].kind!=C_SOURCE&&o->inputs[i].kind!=C_PREPROCESSED)
            error("LLVM emission requires C input",o->inputs[i].path);
}
static void emit_llvm_units(const Options *o) {
    for(size_t i=0;i<o->count;++i) {
        const Input in=o->inputs[i];const char *raw=in.path;
        const char *source=raw[0]=='-'&&!eq(raw,"-")?absolute(raw):raw;
        char stem[32];snprintf(stem,sizeof(stem),"llvm%zu",i);
        const char *ir=scratch_path(stem,".ll");
        const char *output=o->output?o->output:
            artifact(raw,o->stage==ASSEMBLY?".ll":".bc");
        Args fe_flags={0};
        if(in.kind==C_PREPROCESSED)push(&fe_flags,"--preprocessed-linemarkers");
        frontend(o,&fe_flags,"--emit-llvm-ir",ir,source);
        free(fe_flags.v);
        if(o->stage==ASSEMBLY){if(!o->dry)publish(ir,output);continue;}
        const char *bc=scratch_path(stem,".bc");
        Args cmd={0};
        push(&cmd,o->llvm_clang);push(&cmd,"--target=x86_64-unknown-linux-gnu");
        push(&cmd,o->llvm_opt?o->llvm_opt:"-O0");
        push(&cmd,"-x");push(&cmd,"ir");
        push(&cmd,"-c");push(&cmd,"-emit-llvm");
        if(o->lto)push(&cmd,o->lto==LLVM_LTO_THIN?"-flto=thin":"-flto=full");
        push(&cmd,ir);push(&cmd,"-o");push(&cmd,bc);
        run(o,&cmd);free(cmd.v);
        if(!o->dry)publish(bc,output);
    }
}
static void compile(const Options *o) {
#if defined(AIR_ENABLE_REFLECTION)
    if(o->reflect_output) {
        if(o->stage!=OBJECT||o->lto||o->emit_llvm||o->dep||o->holyc||o->jit||
           o->target!=TARGET_X86_64||o->count!=1||
           (o->inputs[0].kind!=C_SOURCE&&o->inputs[0].kind!=C_PREPROCESSED))
            error("-freflection=FILE requires one native x86-64 C input with -c, without LTO or dependency output",NULL);
        const char *primary=o->output?o->output:artifact(o->inputs[0].path,".o");
        if(eq(primary,"-"))
            error("AIR reflection requires a named object output",NULL);
        if(eq(primary,o->reflect_output))
            error("AIR reflection output must differ from the object output",primary);
        if(!o->dry) {
            struct stat st;
            if(!lstat(o->reflect_output,&st)||errno!=ENOENT)
                error("AIR reflection output must be a new file",o->reflect_output);
        }
    }
#endif
    if (o->emit_llvm) check_llvm(o);
    else {
        if (o->lto && o->stage <= ASSEMBLY)
            error("native AIR LTO is not supported; use -emit-llvm -c for hosted x86-64 LLVM LTO bitcode",NULL);
        if (o->integrated_as && o->mode16)
            error("integrated assembly only supports x86-64 ELF", "-m16");
        if (o->integrated_as)
            for(size_t j=0;j<o->assembler_flags.n;++j)
                if(o->target!=TARGET_X86_64 ||
                   (!eq(o->assembler_flags.v[j],"--version") &&
                    !eq(o->assembler_flags.v[j],"--noexecstack") &&
                    !eq(o->assembler_flags.v[j],"-mrelax-relocations=no")))
                    error("integrated assembly does not support assembler passthrough flag",o->assembler_flags.v[j]);
    }
    for (size_t j=0;j<o->assembler_flags.n;++j) if (eq(o->assembler_flags.v[j],"--version")) {
        if (o->stage!=OBJECT) error("assembler version probing requires assembly-only input with -c",NULL);
        for (size_t i=0;i<o->count;++i)
            if (o->inputs[i].kind!=ASM_INPUT && o->inputs[i].kind!=ASM_CPP)
                error("assembler version probing requires assembly-only input with -c",NULL);
        if(o->integrated_as){puts("AIR Assemblair (integrated x86-64 ELF assembler) 0.2");return;}
        Args cmd={0};
        push(&cmd,o->assembler); push(&cmd,"--version");
        run(o,&cmd); free(cmd.v); return;
    }
    size_t sources=0, stdin_inputs=0;
    bool has_c23_input=false;
    for (size_t i=0;i<o->count;++i) if (o->inputs[i].kind<ELF_INPUT) {
        ++sources;
        if (o->inputs[i].kind==C_SOURCE||o->inputs[i].kind==C_PREPROCESSED)
            has_c23_input=true;
        if (eq(o->inputs[i].path,"-")) ++stdin_inputs;
    }
    bool linking=o->stage==LINK;
    if (!o->count || (!linking && !sources)) error("no applicable source files",NULL);
    if (o->output && !linking && sources>1) error("cannot specify -o with multiple sources outside link mode",NULL);
    if (linking && eq(o->output,"-")) error("cannot link executable output to standard output",NULL);
    if (o->depfile && sources>1) error("one -MF output cannot serve multiple translation units",NULL);
    if ((o->depfile || o->dep_targets.n || o->phony) && !o->dep)
        error("dependency options require -M, -MM, -MD or -MMD",NULL);
    if (stdin_inputs>1) error("standard input can be used only once",NULL);
    /* AIRBC is a single freestanding C translation unit written directly
       as bytecode. It cannot be assembled or linked as a native object. */
    bool emit_airbc=o->target==TARGET_AIRBC&&o->stage<=ASSEMBLY;
    if(emit_airbc&&(o->stage!=OBJECT||!o->freestanding||o->count!=1||
       !has_c23_input||o->holyc||o->jit||o->dep))
        error("AIRBC code generation requires -c -ffreestanding and one C input",NULL);
    /* Other unsupported C targets must not fall through to native x86-64. */
    if (has_c23_input&&o->stage<=ASSEMBLY && !emit_airbc &&
        o->target!=TARGET_X86_64&&o->target!=TARGET_AARCH64&&o->target!=TARGET_RV64&&
        o->target!=TARGET_WASM64&&o->target!=TARGET_WASM32&&o->target!=TARGET_S390X&&
        o->target!=TARGET_E2K)
        error("C23 code generation is not implemented for this target "
              "(supported: x86_64, aarch64, riscv64, s390x, e2k, wasm64)",o->target_triple);
    if(o->sanitize&&(o->target!=TARGET_X86_64||o->abi_profile.preset!=AIR_ABI_SYSV||o->freestanding||o->holyc||o->jit||o->emit_llvm||o->lto||o->mode16||o->memory_profile))
        error("native sanitizers currently require hosted x86-64 SysV C AOT",NULL);
    if(o->sanitize&&linking)for(size_t j=0;j<o->count;++j)if(o->inputs[j].kind==LINK_OPTION){
        const char *p=o->inputs[j].path;
        if(no_default_runtime(p)||eq(p,"-nostartfiles")||((o->sanitize&AIR_SAN_ADDRESS)&&eq(p,"-static")))
            error("native sanitizer requires the hosted runtime and supported link mode",p);
    }
    validate_cross_contract(o,linking);
    /* Inline assembly is GNU-syntax text; only the x86-64 IAS understands it.
       RISC C code still goes through the integrated assembler directly. */
    if (setenv("AIRCC_AS",o->assembler,1)||
        (o->integrated_as&&o->target==TARGET_X86_64
             ?setenv("AIRCC_INTERNAL_AS","1",1):setenv("AIRCC_INTERNAL_AS","0",1)))
        error("cannot configure assembler",strerror(errno));
    if (o->dry) tempdir="<temporary>";
    if(o->emit_llvm){emit_llvm_units(o);return;}
    Args link={0};
    push(&link,o->linker);
    if(o->sanitize&AIR_SAN_ADDRESS)push(&link,"-fsanitize=address");
    if (o->target != TARGET_X86_64 && o->sysroot) push(&link,cat("--sysroot=",o->sysroot));
    bool use_runtime = o->target == TARGET_X86_64;
    for (size_t i=0;i<o->count;++i) {
        InputKind kind=o->inputs[i].kind;
        const char *raw=o->inputs[i].path;
        if (kind>=ELF_INPUT) {
            if (linking) {
                bool bitcode=false;
                const char *path=kind==ELF_INPUT&&!o->dry?prebuilt(o,raw,&bitcode):raw;
                /* In dry-run mode filenames need not exist. At least preserve
                   the explicit .bc contract in the reported link command. */
                if (kind==ELF_INPUT && o->dry && eq(strrchr(basename_of(raw),'.'),".bc"))
                    bitcode=true;
                /* clang interprets .bc as a compile input; hand raw modules to
                   the linker without renaming, reordering or invoking clang -cc1. */
                if (bitcode) push(&link,"-Xlinker");
                push(&link,path);
            }
            if (kind==LINK_OPTION && no_default_runtime(raw))
                use_runtime=false;
            continue;
        }
        const char *path=raw[0]=='-'&&!eq(raw,"-")?absolute(raw):raw;
        char stem[32];
        snprintf(stem,sizeof(stem),"tu%zu",i);
        const char *output=o->output;
        if (o->stage==DEPENDENCIES && o->depfile) output=o->depfile;
        if (!output) {
            const char *suffix=o->stage==OBJECT?(emit_airbc?".airbc":".o"):
                o->stage==ASSEMBLY?".s":o->stage==DUMP_CIR?".cir":NULL;
            output=suffix?artifact(raw,suffix):"-";
        }
        Args deps={0};
        add_deps(o,&deps,raw,output);
#if defined(AIR_ENABLE_REFLECTION)
        const char *reflection=NULL;
        if(o->reflect_output) {
            reflection=scratch_path(stem,".air-reflect");
            push(&deps,cat("--air-reflection-output=",reflection));
        }
#endif
        bool c_source=kind==C_SOURCE||kind==C_PREPROCESSED;
        if(kind==C_PREPROCESSED)push(&deps,"--preprocessed-linemarkers");
        if(kind==ASM_CPP){
            push(&deps,"--assembler-cpp");
            if(o->mode16)push(&deps,"--assembler-i386");
            if(o->march_i386)push(&deps,"--assembler-tune-i386");
            if(o->debug)push(&deps,"--assembler-source-lines");
        }
        if (kind==C_HEADER) {
            /* The frontend publishes atomically beside the destination after
               checking the original input(s). No assembler or linker runs. */
            push(&deps,"--air-write-pch");
            frontend(o,&deps,o->stage==PREPROCESS?"-E":o->stage==SYNTAX?"-fsyntax-only":"--emit-air-obj",output,path);
            continue;
        }
        if (o->stage==SYNTAX) {
            if (!c_source) error("-fsyntax-only requires C input",NULL);
            frontend(o,&deps,"-fsyntax-only","-",path);
        } else if (o->stage==PREPROCESS || o->stage==DEPENDENCIES) {
            if (kind==ASM_INPUT && o->stage==PREPROCESS)
                error("-E cannot preprocess raw assembly; use -x assembler-with-cpp",NULL);
            const char *pp=scratch_path(stem,".pp");
            frontend(o,&deps,o->stage==PREPROCESS?"-E":NULL,pp,path);
            if (!o->dry) publish(pp,output);
        } else if (o->stage==DUMP_CIR) {
            if (!c_source) error("--emit-cir requires C input",NULL);
            const char *cir=scratch_path(stem,".cir");
            frontend(o,&deps,"--emit-cir",cir,path);
            if (!o->dry) publish(cir,output);
        } else if (emit_airbc) {
            const char *bc=scratch_path(stem,".airbc");
            frontend(o,&deps,"--emit-air-bc",bc,path);
            if(!o->dry) publish(bc,output);
        } else {
            /* Wasm64 C input is emitted as a finished binary module, not as
               assembly for wasm-as. */
            bool wasm_module=c_source&&(o->target==TARGET_WASM64||o->target==TARGET_WASM32)&&o->stage!=PREPROCESS;
            /* Ordinary C goes straight to an ELF object in one frontend
               process when the integrated assembler is selected for its
               native x86-64 ELF target. Raw assembly and other targets keep
               the text path below. */
            bool direct_object=c_source&&!wasm_module&&o->stage!=ASSEMBLY&&
                o->integrated_as&&
                (o->target==TARGET_X86_64||o->target==TARGET_AARCH64||o->target==TARGET_RV64)&&
                (linking||!eq(output,"-"));
            const char *as=kind==ASM_INPUT?path:(direct_object?NULL:scratch_path(stem,".s"));
            if (kind!=ASM_INPUT && !direct_object)
                frontend(o,&deps,wasm_module?(o->wasm_object?"--emit-wasm-object":"--emit-wasm-module")
                                   :(c_source?"--emit-air-asm":"-E"),as,path);
            if (o->stage==ASSEMBLY) {
                if (!o->dry) publish(as,output);
            } else if (o->target==TARGET_E2K && kind!=ASM_INPUT) {
                /* E2K has no external assembler/linker in this toolchain: the
                   driver packs the AIR text into a self-contained ELF64
                   executable (entry trampoline included). */
                if (linking)
                    error("E2K C23 output is a self-contained executable; compile with -c and run it under qemu-e2k",NULL);
                const char *elf=scratch_path(stem,".e2k.elf");
                if (!o->dry) {
                    const char *why=aircc_e2k_pack_file(as,elf,"main");
                    if (why) error(why,NULL);
                    publish(elf,output);
                }
            } else if (wasm_module) {
                if (linking) push(&link,as);
                else if (!o->dry) publish(as,output);
            } else {
                bool direct_out=direct_object && !linking && !o->dry &&
                    o->count==1 && !eq(output,"-");
                const char *obj=direct_out ? output : scratch_path(stem,".o");
                bool object_ready=false;
                if (direct_object) {
                    char *diagnostic=NULL;
                    object_ready=frontend_object(o,&deps,obj,path,&diagnostic);
                    if (!object_ready) {
                        if (direct_out) {
                            unlink(output);
                            obj=scratch_path(stem,".o");
                            direct_out=false;
                        }
                        const char *why=diagnostic?diagnostic:"unsupported input";
                        const char *detail=strstr(why,"error: ");
                        if (detail) why=detail+7;
                        if (o->verbose)
                            fprintf(stderr,"aircc: integrated assembler rejected this "
                                           "translation unit (%s); retrying with textual "
                                           "assembly and %s\n",why,o->assembler);
                        free(diagnostic);
                    }
                }
                if (!object_ready) {
                    if (direct_object) {
                        /* The retry must measure inline asm with the same
                           external assembler that will assemble the text. */
                        if (!as) as=scratch_path(stem,".s");
                        bool internal=o->integrated_as;
                        if (internal && unsetenv("AIRCC_INTERNAL_AS"))
                            error("cannot configure assembler",strerror(errno));
                        frontend(o,&deps,"--emit-air-asm",as,path);
                        assemble_external(o,kind,as,obj);
                        if (internal && setenv("AIRCC_INTERNAL_AS","1",1))
                            error("cannot configure assembler",strerror(errno));
                    } else {
                        assemble_native(o,kind,as,obj,path);
                    }
                }
                if (linking) push(&link,obj);
                else if (!o->dry && !direct_out) {
                    publish(obj,output);
                }
                if (!linking && !o->dry) {
#if defined(AIR_ENABLE_REFLECTION)
                    if(reflection) {
                        embed_reflection(o,reflection,output);
                        publish_reflection(reflection,o->reflect_output);
                    }
#endif
                }
            }
        }
        free(deps.v);
    }
    if (linking && (o->target==TARGET_WASM64||o->target==TARGET_WASM32)) {
        if (o->wasm_object) {
            /* Relocatable objects: let wasm-ld lay out memory and resolve
               cross-object symbols. The initial memory must cover the frame
               arena (the linker cannot see the frontend's frame addresses). */
            if (!tool_on_path(o->linker))
                error("Wasm linker not found in PATH (install wasm-ld or pass --air-linker=)",o->linker);
            Args cmd={0};
            push(&cmd,o->linker);
            push(&cmd,o->target==TARGET_WASM64?"-mwasm64":"-mwasm32");
            push(&cmd,"--no-entry"); push(&cmd,"--allow-undefined");
            push(&cmd,"--initial-memory=1114112");
            for(size_t i=1;i<link.n;i++)push(&cmd,link.v[i]);
            push(&cmd,"-o"); push(&cmd,o->output?o->output:"a.out");
            run(o,&cmd); free(cmd.v);
        } else {
            /* aircc emits a finished Wasm module, not a relocatable object, so
               wasm-ld (which requires objects with a linking section) cannot
               relink it. A single translation unit is already linked. */
            if (link.n!=2)
                error("Wasm linking of multiple objects needs relocatable Wasm objects "
                      "(wasm-ld rejects finished modules)",o->target_triple);
            if (!o->dry) publish(link.v[1],o->output?o->output:"a.out");
        }
        free(link.v); return;
    }
    if (linking) {
        if (link.n==1) error("no link inputs",NULL);
        /* Explicit selection is independent of -nostdlib: use only the
           requested archive; do not re-enable CRT, hosted libc or libm. */
        if(o->memory_profile){
            if(!o->memory_archive)error("cannot locate the requested libaircc-memory.a next to aircc or in its libexec directory",NULL);
            push(&link,"-Wl,--push-state,--no-whole-archive");
            push(&link,o->memory_archive);
            push(&link,"-Wl,--pop-state");
        }
        if(o->native_memory_profile){
            if(!o->native_memory_archive)error("cannot locate the requested libaircc-native-memory.a",NULL);
            push(&link,"-Wl,--push-state,--no-whole-archive");
            push(&link,o->native_memory_archive);
            push(&link,"-Wl,--pop-state");
        }
        if(o->sanitize){
            if(!o->sanitize_archive)error("cannot locate libaircc-sanitize.a",NULL);
            push(&link,o->sanitize_archive);
        }
        if(o->pgo_gen){
            if(!o->pgo_archive)error("cannot locate libaircc-pgo.a next to aircc or in its libexec directory",NULL);
            push(&link,"-Wl,-u,__air_pgo_rt_anchor");
            push(&link,o->pgo_archive);
        }
        if (o->runtime && use_runtime) {
            push(&link,o->dry?o->runtime:prebuilt(o,o->runtime,NULL));
            push(&link,"-lm");
        }
        /* A support archive is pulled only for undefined posit operators.
           This also covers .o and .a inputs without scanning their symbols.
           Do not inherit a preceding --whole-archive from the user. The
           archive's math helpers (powl, fmodl) resolve from libm, which is
           a separate library on ELF targets. */
        if (o->posit_runtime && use_runtime) {
            push(&link,"-Wl,--push-state,--no-whole-archive,--as-needed");
            push(&link,o->posit_runtime);
            /* Extracted posit math can require libm (e.g. powl). Keep
               it after the archive, and out of unused programs' DT_NEEDED. */
            push(&link,"-lm");
            push(&link,"-Wl,--pop-state");
        }
        /* 16-byte atomics call libatomic. Keep it after the objects that may
           reference it and under --as-needed so programs that never do are
           byte-identical; a freestanding link has to name the library. */
        if (use_runtime) {
            push(&link,"-Wl,--push-state,--as-needed");
            push(&link,"-latomic");
            push(&link,"-Wl,--pop-state");
        }
        push(&link,"-o"); push(&link,o->output?o->output:"a.out");
        run(o,&link);
    }
    free(link.v);
}
static void help(void) {
    puts("Usage: aircc [options] file...\n"
#ifdef AIRCC_PAIRED_ENTRYPOINTS
         "  --aiwnios ARG...    run the paired runtime with literal arguments\n"
         "  -std=holyc --jit SOURCE.HC    compile and run one HolyC project entry\n"
#endif
#ifdef AIRCC_HOLYC_CLASSIC_ABI
         "  -std=holyc --jit -mabi=native|legacy-aiwn|templeos-bridge [-mholytls-model=hosted] SOURCE.HC\n"
         "                    (native/legacy-aiwn and hosted TLS are parsed-only; the companion selects the ABI)\n"
#ifdef AIRCC_HOLYC_REGVA
         "  -std=holyc --jit -mabi=aiwn-sysv SOURCE.HC  (private register variadic entries)\n"
#endif
#endif
         "  -E / -M / -MM       preprocess or emit Make dependencies\n"
#if defined(AIR_ENABLE_REFLECTION) && !defined(AIR_C23_WASI_HOST)
         "  -freflection=FILE   save optional .air.reflect data for one x86-64 C -c input\n"
#endif
         "  -fsyntax-only       check syntax and types\n"
         "  --emit-cir          dump typed C IR\n"
         "  -fsanitize=address,undefined  native hosted x86-64 SysV sanitizer instrumentation\n"
         "  -fno-sanitize-recover=LIST     abort on the selected sanitizer report\n"
         "  --airbc-entry=NAME  select C symbol as entry 0 of an AIRBC bundle\n"
         "  -emit-llvm -S       write LLVM IR via the common CIR->AIR scalar backend\n"
         "  -emit-llvm -c       write LLVM bitcode via Clang (LTO mode optional)\n"
         "  -flto[=thin|full]   LLVM bitcode only: requires -emit-llvm -c on hosted x86-64\n"
         "                    native AIR LTO is not supported\n"
         "  -S / -c             generate AIR assembly or a relocatable ELF object\n"
         "  -g / -g0           enable / disable native debug information\n"
         "  -mabi=PRESET        select ABI/TLS profile (sysv, ms, aapcs64, lp64d, s390x, e2k, airbc, wasm64)\n"
         "  -mtls-model=MODEL   host, fs-peephole, fs-gs-real, global-exec, local-exec, emulated\n"
         "  --target=TRIPLE     x86_64-unknown-linux-gnu, aarch64-linux-gnu, riscv64-linux-gnu, s390x-linux-gnu, e2k-linux-gnu, airbc, wasm32-wasi, wasm64-wasi\n"
         "  -mlong-double-64 / -mlong-double-80    select the x86-64 long double ABI\n"
         "  -fno-exceptions    accepted (exception handling is unsupported)\n"
         "  -### / -v           show commands without / with execution\n"
         "  -x c-header HEADER -o FILE.pch; -include-pch FILE.pch (explicit native prefix)\n"
         "  -I, -iquote, -isystem, -D, -U, -include, -std=, -nostdinc, -ffreestanding\n"
         "  -MD, -MMD, -MF, -MT, -MQ, -MP\n"
         "  -fuse-ld=bfd|gold|lld|mold, -L, -l, -Wl,..., -Xlinker, -shared, -static, -pthread\n"
         "  --air-fe=PATH, --air-as=PATH, --air-linker=PATH, --air-runtime=PATH\n"
         "  --[no-]air-x64-frame-chain            Keep RBP without dummy stack space in proven -fno-omit-frame-pointer leaves\n"
         "  --[no-]air-c-direct-scalar-homes       Promote proven local scalars in direct optimized debug/frame-pointer functions\n"
         "  --[no-]air-c-large-dispatch              Keep hot private dispatch state and packed instruction words in registers (-O3)\n"
         "  --[no-]air-c-dispatch-homes              Promote hot private switch locals across calls (opt-in)\n"
         "  --[no-]air-var-home-reuse                Reuse disjoint integer variable homes (opt-in)\n"
         "  --[no-]air-x64-scalar-fp-mem           Fold scalar FP memory operands (default at -O3 and -O3-aggressive)\n"
         "  --[no-]air-tail-framed-locals       Promote proven private tail-handler locals with forced frame pointer (-O3)\n"
         "  --[no-]air-tail-handler-homes       Prove scalar homes in optimized debug tail handlers (-O3)\n"
         "  --[no-]air-tail-word-forward        Forward unsigned byte slices of private words in tail handlers (-O3)\n"
         "  --[no-]air-tail-once-blocks         Flatten safe literal do/while(0) in mandatory tail handlers (-O3)\n"
         "  --[no-]air-logical-value-chains      Share nested short-circuit value joins (native x64 -O3)\n"
         "  --[no-]air-private-record-copy       Stage small private integer-record transfers at native O3\n"
         "  --[no-]air-bitfield-span-loads     Read the exact span of ordinary unsigned pointer bit-fields at native O3\n"
         "  --[no-]air-dead-entry-homes        Elide unread private scalar entry homes at native O3\n"
         "  --[no-]air-sroa-small-partitions   Scalarize fully covered private 12-byte record copies at native O3\n"
         "  --[no-]air-record-select-inline      Normalize private small-record selections for native O3 inlining\n"
         "  --[no-]air-large-dispatch-leaves     Inline small private leaves and conditional record helpers in large x64 dispatches (-O3)\n"
         "  --[no-]air-inline-constant-dispatch     Inline private constant switches (aggressive default)\n"
         "  --[no-]air-dominated-facts              Reuse guarded values in small x64 AOT leaves (opt-in)\n"
         "  --air-x64-icache-align=N / --air-x64-icache-pad=N  Tune active x64 I-cache layout (default 64/0)\n"
         "  --[no-]air-c-private-scalar-snapshot      Forward exact private scalar memcpy reads (x64 O2+, opt-in)\n"
         "  --[no-]air-c-sroa-snapshot               Elide short private copy temporaries (x64 O2+, opt-in)\n"
         "  --[no-]air-loop-forward                  Loop recurrence forwarding (x64 O3-aggressive)\n"
         "  --[no-]air-abi-transfer                 Forward proven native x64 ABI transfers at -O3\n"
         "  --[no-]air-compact-wide-div             Shared local wide divmod helper at native x64 -O3\n"
         "  --[no-]air-x64-void-return               Omit synthetic zero results for native C void returns (aggressive)\n"
         "  --[no-]air-x64-narrow-store-load         Select native load width for a single low-dword sink (aggressive)\n"
         "  --[no-]air-sched-hazard-cert             RISC shared-CIR scheduler certificate (default on)\n"
         "  --[no-]air-call-affinity                 Prefer outgoing SysV integer argument registers (opt-in)\n"
         "  --[no-]air-graph-labels                  Admit verified computed-goto labels when graph allocation is on (opt-in)\n"
         "  --air-freestanding-memory               Use bundled memory/string ABI (-ffreestanding, x64 SysV user mode)\n"
         "  --[no-]air-native-bulk-memory             Native target-wide bulk memory loops (off by default)\n"
         "  --[no-]air-native-bulk-memory-runtime     Private AIR large-copy/fill runtime (also pass when linking)\n"
         "  --[no-]air-fixed-memory-builtins        Native x86-64 fixed-size explicit memory builtins (off by default)\n"
         "  --[no-]air-unroll-jam            Pair independent rows in small nested loops (x64 SysV aggressive, opt-in)\n"
         "  --[no-]air-cross-snapshots       Reuse scalar cross-SSA block snapshots (opt-in)\n"
         "  --[no-]air-cross-direct-exports  Prove immutable exported SSA definitions directly (opt-in)\n"
         "  --[no-]air-graph-regalloc                Native x86-64 graph allocator (default at -O3 only)\n"
         "  --air-fn-layout-align=BYTES      Hot function alignment, power of two (default 64)\n"
         "  --air-fn-layout-cold=PERCENT     Cold function split threshold, 0 to 100 (default 1)\n"
         "  --air-schedule=fast|full|egraph   E-graph at -O2/-O3; full skips e-graph rewrites\n"
         "  --air-tier3, -O3-aggressive      AOT heavy caps plus reviewed native cross-SSA experiments\n"
         "  --no-air-retain-values / --no-air-retain-exports   Disable private or exported word reuse under -O3-aggressive\n"
         "  --[no-]air-cross-ssa             Native cross-block SSA admission\n"
         "  --[no-]air-cross-alloc           Cross-SSA allocation\n"
         "  --[no-]air-cross-simd            Cross-block typed SIMD residency\n"
         "  --[no-]air-cross-loop-loans      SysV cross-SSA spill reload loan\n"
         "  --[no-]air-regional-split        Cost-based regional live-range splitting (aggressive default)\n"
         "  --[no-]air-c-direct-risc-frame-offsets   Direct typed frame offsets, native AArch64/RV64 C (aggressive default)\n"
         "  --[no-]air-cross-edge-transfers  Native resident scalar phi-edge transfers (aggressive default)\n"
         "  -fvisibility={default,hidden,internal,protected}   ELF definition visibility\n"
         "  --air-global-ssa / --no-air-global-ssa   Opt-in small leaves at -O1; default at -O2/-O3\n"
         "  --air-licm / --no-air-licm               Guarded pure loop hoisting at -O2/-O3\n"
         "  --air-remat / --no-air-remat             Rematerialize cheap spills (default at -O1+)\n"
         "  --[no-]air-lowbits-operands              Narrow-result integer operand lowering (x64 SysV, default at -O2+)\n"
         "  --air-multi-address / --no-air-multi-address  Experimental pressure-neutral address reuse\n"
         "  --air-cfg-thread / --no-air-cfg-thread   Bounded CFG threading (default at -O1+)\n"
         "  --air-cmov                             Cost-model SELECT branch/cmov choice\n"
         "  --air-local-slots                      Promote private block-local frame slots\n"
         "  --air-shared-epilogue                  Share one x64 return epilogue\n"
         "  --[no-]air-strict-aliasing             Proven alias facts and load forwarding (default at -O2+)\n"
         "  --[no-]air-tbaa                        ISO C source TBAA (default at -O2+; -fno-strict-aliasing disables)\n"
         "  --[no-]air-vector-aa                   Wide vector/small-mem byte-range & restrict AA (default at -O2+)\n"
         "  --air-indirect-mem2reg / --no-air-...   CIR mem2reg across computed gotos (-O2 default)\n"
         "  --[no-]air-indirect-ssa                Finite computed-goto SSA target analysis (-O2+, opt-in)\n"
         "  --[no-]air-label-sched                 Schedule verified block-entry ELF labels (-O2+, opt-in)\n"
         "  --[no-]air-label-combine               Local combines on verified label functions (-O2+, opt-in)\n"
         "  --[no-]air-indirect-sccp               Bounded indirect-edge constant propagation (-O2+, opt-in)\n"
         "  --[no-]air-indirect-gvn                Dominator reuse across proven indirect edges (-O2+, opt-in)\n"
         "  --air-x64-bucket-layout                 Opt-in bounded native x64 block placement\n"
         "  --air-opt-stats                         Print per-function x64 spill statistics\n"
         "  --[no-]air-global-regalloc            Whole-function x64 register allocation (default at -O3)\n\n"
         "Linux x86-64 SysV. Links use GNU binutils and the system GCC link driver.");
}
#endif /* !AIR_C23_WASI_HOST */
static bool version_requested(const Args *a) {
    bool yes=a->n==1 && eq(a->v[0],"-v");
    for (size_t i=0;i<a->n;++i) {
        const char *s=a->v[i];
        if (eq(s,"--version")) yes=true;
        else if (!eq(s,"-v") && !prefix(s,"-fgnuc-version=") && !prefix(s,"-std=")) return false;
    }
    return yes;
}
#ifndef AIR_C23_WASI_HOST
static void default_tools(Options *o) {
    const char *exe=realpath("/proc/self/exe",NULL);
    if (!exe) error("cannot locate aircc executable",strerror(errno));
    o->self=exe;
    const char *dir=dirname_of(exe);
    const char *installed=joinpath(dir,AIRCC_LIBEXEC_REL);
    const char *frontend_path=joinpath(dir,"airc23-fe");
    const char *include_path=joinpath(dir,"air-c23-include");
    if (access(frontend_path,X_OK)) frontend_path=joinpath(installed,"airc23-fe");
    if (access(include_path,R_OK)) include_path=joinpath(installed,"include");
    if (!env_or("AIRC23_INCLUDE",NULL) && !access(include_path,R_OK))
        if (setenv("AIRC23_INCLUDE",include_path,1)) error("cannot configure bundled headers",strerror(errno));
    o->fe=env_or("AIRC23_FE",access(frontend_path,X_OK)?"airc23-fe":frontend_path);
    o->assembler=env_or("AIRCC_AS","as");
    o->explicit_as=env_or("AIRCC_AS",NULL)!=NULL;
    o->llvm_clang=env_or("AIRCC_CLANG","clang");
    o->linker=env_or("AIRCC_LINKER","gcc");
    o->explicit_linker=env_or("AIRCC_LINKER",NULL)!=NULL;
    o->runtime=env_or("AIRCC_RUNTIME",NULL);
    const char *mem_archive=joinpath(dir,"libaircc-memory.a");
    if(access(mem_archive,R_OK))mem_archive=joinpath(installed,"libaircc-memory.a");
    if(!access(mem_archive,R_OK))o->memory_archive=mem_archive;
    const char *native_mem_archive=joinpath(dir,"libaircc-native-memory.a");
    if(access(native_mem_archive,R_OK))native_mem_archive=joinpath(installed,"libaircc-native-memory.a");
    if(!access(native_mem_archive,R_OK))o->native_memory_archive=native_mem_archive;
    const char *san_archive=joinpath(dir,"libaircc-sanitize.a");
    if(access(san_archive,R_OK))san_archive=joinpath(installed,"libaircc-sanitize.a");
    if(!access(san_archive,R_OK))o->sanitize_archive=san_archive;
    const char *pgo_archive=joinpath(dir,"libaircc-pgo.a");
    if(access(pgo_archive,R_OK))pgo_archive=joinpath(installed,"libaircc-pgo.a");
    if(!access(pgo_archive,R_OK))o->pgo_archive=pgo_archive;
    const char *posit_archive=joinpath(dir,C23_POSIT_RT_ARCHIVE);
    if(access(posit_archive,R_OK))posit_archive=joinpath(installed,C23_POSIT_RT_ARCHIVE);
    if(!access(posit_archive,R_OK))o->posit_runtime=posit_archive;
}
#endif
static bool plugin_query(const Args *a) {
    bool found=false;
    for(size_t j=0;j<a->n;j++) {
        const char *s=a->v[j];
        if(eq(s,"-print-file-name=plugin"))found=true;
        else if(!prefix(s,"-std=")&&!prefix(s,"-fgnuc-version=")&&!eq(s,"-m64"))return false;
    }
    return found;
}
#ifdef AIR_C23_WASI_HOST
#include "wasi_driver.inc"
#else
#include "native_holyc_dispatch.inc"
#endif

int main(int argc, char **argv) {
#if defined(AIRCC_INPROC_FE) && !defined(AIR_C23_WASI_HOST)
    if(argc>1 && eq(argv[1],"--air-internal-pch-frontend"))
        return airc23_fe_main(argc-1,argv+1);
#endif
#ifdef AIRCC_PAIRED_ENTRYPOINTS
    /* The legacy shell owns its argument grammar, including literal @files.
     * Choose the personality on raw argv, never on a response expansion or
     * an option operand. The runtime binary is not this multicall driver. */
    bool legacy=argc>0 && eq(basename_of(argv[0]),"aiwnios");
    if (legacy && argc>1 && eq(argv[1],"--aircc")) {
        ++argv; --argc; legacy=false;
    } else if (legacy && argc>1 && (eq(argv[1],"-std=holyc") || eq(argv[1],"--jit"))) {
        legacy=false;
    } else if (!legacy && argc>1 && eq(argv[1],"--aiwnios")) {
        ++argv; --argc; legacy=true;
    }
    if (legacy) {
        check_paired_runtime();
        argv[0]=(char *)AIRCC_HOLYC_EXECUTABLE;
        execv(argv[0],argv);
        error("cannot run Aiwnios companion",strerror(errno));
    }
#endif
    Args a={0};
    struct stat seen[32];
    for (int i=1;i<argc;++i) expand(&a,argv[i],seen,0);
    dispatch_holyc(&a);
    const char *single=a.n==1?a.v[0]:NULL;
    if (eq(single,"--help") || eq(single,"-help")) { help(); return 0; }
    if (version_requested(&a)) { puts("aircc 0.2 (standalone C23 frontend; AIR x86-64 System V backend)"); return 0; }
    if (eq(single,"-dumpmachine") || eq(single,"-print-target-triple")) {
        puts("x86_64-unknown-linux-gnu"); return 0;
    }
    if (((a.n==2 && prefix(a.v[0],"--target=") && (eq(a.v[1],"-dumpmachine") || eq(a.v[1],"-print-target-triple"))) ||
         (a.n==3 && eq(a.v[0],"-target") && (eq(a.v[2],"-dumpmachine") || eq(a.v[2],"-print-target-triple"))))) {
        const char *t = a.n==2 ? a.v[0]+9 : a.v[1];
        if (eq(t,"aarch64") || eq(t,"aarch64-linux-gnu") || eq(t,"aarch64-unknown-linux-gnu") || eq(t,"aarch64-none-elf")) {
            puts("aarch64-linux-gnu"); return 0;
        }
        if (eq(t,"riscv64") || eq(t,"riscv64-linux-gnu") || eq(t,"riscv64-unknown-linux-gnu") || eq(t,"riscv64-none-elf")) {
            puts("riscv64-linux-gnu"); return 0;
        }
        if (eq(t,"x86_64") || eq(t,"x86_64-linux-gnu") || eq(t,"x86_64-unknown-linux-gnu")) {
            puts("x86_64-unknown-linux-gnu"); return 0;
        }
        error("unsupported target triple (supported: x86_64-unknown-linux-gnu, aarch64-linux-gnu, riscv64-linux-gnu)", t);
    }
    if (eq(single,"-dumpversion")) { puts("0.2"); return 0; }
    /* AIR exposes one native LP64 multilib; it lives in the default directory. */
    if (eq(single,"-print-multi-directory")) { puts("."); return 0; }
    /* The lookup convention is to print the name unchanged for absent
       files. A GNU compatibility profile must not advertise GCC plugins. */
    if (plugin_query(&a)) { puts("plugin"); return 0; }
#ifdef AIR_C23_WASI_HOST
    Options o={.integrated_as=true,.unroll_loops=-1,.slp=-1,.sanitize_recover=AIR_SAN_UNDEFINED,.sanitize_scope=true};
    default_tools(&o);
    if (single && (eq(single,"-print-libgcc-file-name") || eq(single,"-print-search-dirs") ||
                   prefix(single,"-print-file-name=") || prefix(single,"-print-prog-name=")))
        error("host linker queries are not supported in WASI aircc",single);
#else
    Options o={.integrated_as=AIR_C23_DEFAULT_INTEGRATED_AS!=0,.unroll_loops=-1,.slp=-1,.sanitize_recover=AIR_SAN_UNDEFINED,.sanitize_scope=true};
    default_tools(&o);
    if (single && (eq(single,"-print-libgcc-file-name") || eq(single,"-print-search-dirs") ||
                   prefix(single,"-print-file-name=") || prefix(single,"-print-prog-name="))) {
        Args cmd={0};
        push(&cmd,o.linker); push(&cmd,single); run(&o,&cmd); return 0;
    }
#endif
    parse(&o,&a);
    if(o.pch_load){
#if !defined(__linux__) || defined(AIR_C23_WASI_HOST)
        error("native GNU/Linux host required for AIR PCH",NULL);
#endif
        size_t c_inputs=0;
        for(size_t i=0;i<o.count;i++) {
            if(o.inputs[i].kind==C_SOURCE)++c_inputs;
            else if(o.inputs[i].kind<ELF_INPUT)error("-include-pch requires ordinary C input",NULL);
        }
        if(!c_inputs||o.jit||o.holyc)error("-include-pch requires ordinary C input",NULL);
    }
    for(size_t i=0;i<o.count;i++)if(o.inputs[i].kind==C_HEADER){
#if !defined(__linux__) || defined(AIR_C23_WASI_HOST)
        error("native GNU/Linux host required for AIR PCH",NULL);
#endif
        if(o.count!=1||!o.output||eq(o.output,"-")||eq(o.inputs[i].path,"-")||o.dep||
           o.lto||o.emit_llvm||o.jit||o.holyc||o.cir||
           (o.stage!=LINK&&o.stage!=OBJECT&&o.stage!=PREPROCESS&&o.stage!=SYNTAX))
            error("-x c-header requires one C header and a named -o artifact",NULL);
        if(o.stage==LINK)o.stage=OBJECT;
    }
    compile(&o);
    return 0;
}
