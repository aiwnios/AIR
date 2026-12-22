/* WASI-hosted in-process aircc driver path.
 *
 * Included by native_driver.c only when AIR_C23_WASI_HOST is defined.
 * Reuses the driver's response-file expander, option parser, and optimization
 * policy, then invokes airc23_fe_main() in-process with --emit-air-obj (AIR
 * frontend + x86-64 codegen + integrated ELF64 assembler). No fork/exec,
 * host compiler service, or driver linking is performed. */

extern int airc23_fe_main(int argc, char **argv);

static const char wasi_inprocess_sentinel[] = "<in-process>";
static const char *wasi_pending_output;

static void wasi_cleanup(void) {
    if (wasi_pending_output) {
        (void)unlink(wasi_pending_output);
        wasi_pending_output = NULL;
    }
}

static void default_tools(Options *o) {
    o->fe = wasi_inprocess_sentinel;
    o->assembler = wasi_inprocess_sentinel;
    o->linker = wasi_inprocess_sentinel;
    o->llvm_clang = wasi_inprocess_sentinel;
    o->runtime = NULL;
}

static void dispatch_holyc(const Args *a) {
    if (!a->n) return;
    if (eq(a->v[0], "-std=holyc") || eq(a->v[0], "--jit"))
        error("HolyC JIT is not supported in WASI aircc", NULL);
}

static void help(void) {
    puts("Usage: aircc -c [options] [-o out.o] input.c\n"
         "  -c                  compile a single C translation unit to an x86-64 ELF64 object\n"
         "  -o FILE             write relocatable ELF64 object to FILE\n"
         "  -O0 / -O1 / -O2 / -O3 / -Os / -Oz   select optimization tier\n"
         "  -std=..., -ffreestanding, -nostdinc, -I, -iquote, -isystem, -D, -U, -include\n"
         "  -fPIC / -fno-PIC, -fno-omit-frame-pointer, -g / -g0, -mabi=sysv|ms\n"
         "  --air-schedule=fast|full|egraph, --air-global-ssa, --air-licm\n"
         "  -### / -v           show in-process frontend invocation without / with execution\n\n"
         "WASI-hosted in-process driver targeting Linux x86-64 SysV ELF64 objects.\n"
         "Multi-source compilation, assembly inputs, LTO, and linking are unsupported.");
}

static void compile(const Options *o) {
    if (o->fe != wasi_inprocess_sentinel ||
        o->assembler != wasi_inprocess_sentinel ||
        o->linker != wasi_inprocess_sentinel ||
        o->llvm_clang != wasi_inprocess_sentinel ||
        o->runtime != NULL)
        error("external tool and runtime overrides are not supported in WASI aircc", NULL);
    if (!o->integrated_as)
        error("external assembler (-fno-integrated-as) is not supported in WASI aircc", NULL);
    if (o->assembler_flags.n)
        error("integrated assembly does not support assembler passthrough flags", NULL);
    if (o->emit_llvm)
        error("-emit-llvm is not supported in WASI aircc", NULL);
    if (o->lto != LTO_OFF || o->thin_jobs)
        error("LTO is not supported in WASI aircc", NULL);
    if (o->mode16 || o->march_i386 || o->regparm3 || o->stack_boundary2)
        error("-m16 / i386 assembly mode is not supported in WASI aircc", NULL);
    if (o->dep || o->depfile || o->dep_targets.n || o->phony)
        error("dependency generation is not supported in WASI aircc", NULL);

    if (o->stage == LINK)
        error("linking is not supported in WASI aircc; pass -c to compile a single C translation unit", NULL);
    if (o->stage != OBJECT)
        error("only -c object compilation is supported in WASI aircc", NULL);

    for (size_t i = 0; i < o->count; ++i) {
        if (o->inputs[i].kind == LINK_OPTION)
            error("linker options are not supported in WASI aircc", o->inputs[i].path);
        if (o->inputs[i].kind == ELF_INPUT)
            error("ELF/archive inputs are not supported in WASI aircc", o->inputs[i].path);
    }
    if (o->count == 0)
        error("no applicable source files", NULL);
    if (o->count > 1)
        error("WASI aircc supports only a single C translation unit per invocation", o->inputs[1].path);

    const Input in = o->inputs[0];
    if (in.kind != C_SOURCE && in.kind != C_PREPROCESSED)
        error("assembly inputs are not supported in WASI aircc; provide a C translation unit", in.path);

    const char *raw = in.path;
    const char *source = (raw[0] == '-' && !eq(raw, "-")) ? absolute(raw) : raw;
    const char *output = o->output ? o->output : artifact(raw, ".o");

    Args cmd = {0};
    push(&cmd, "airc23-fe");
    if (o->standard) push(&cmd, o->standard);
    if (o->gnuc_version) push(&cmd, o->gnuc_version);
    if (o->x64_abi) push(&cmd, o->x64_abi);
    extend(&cmd, &o->frontend);
    if (in.kind == C_PREPROCESSED) push(&cmd, "--preprocessed-linemarkers");
    push(&cmd, "--emit-air-obj");
    push(&cmd, cat("--air-schedule=", o->schedule));
    if (o->debug) push(&cmd, "-g");
    if (o->frame) push(&cmd, "-fno-omit-frame-pointer");
    push(&cmd, "-o");
    push(&cmd, output);
    push(&cmd, source);

    if (o->dry || o->verbose) print_command(&cmd);
    if (o->dry) {
        free(cmd.v);
        return;
    }

    if (!eq(output, "-")) {
        struct stat st;
        if (stat(output, &st) != 0 && errno == ENOENT) {
            wasi_pending_output = output;
            (void)atexit(wasi_cleanup);
        }
    }

    int status = airc23_fe_main((int)cmd.n, cmd.v);
    free(cmd.v);
    if (status != 0) exit(status);
    wasi_pending_output = NULL;
}
