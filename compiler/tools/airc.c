/* CLI driver: file I/O and target selection only. */
#include "air/air.h"
#include "air/bc_vm.h"
#include "air/bytecode.h"
#include "air/text.h"
#include "air/jvm.h"
#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

static const char *path_basename(const char *path) {
  const char *base = path;
  for (; *path; path++) {
    if (*path == '/'
#ifdef _WIN32
        || *path == '\\'
#endif
    ) base = path + 1;
  }
  return base;
}

/* A path selects the directory; only its basename names the class. */
static char *jvm_class_name(const char *path) {
  const char *base = path_basename(path);
  size_t len = strlen(base);
  if (len <= 6 || strcmp(base + len - 6, ".class")) return NULL;
  len -= 6;
  for (size_t i=0; i<len; i++) {
    char c = base[i];
    if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
          c == '_' || c == '$' || (i && c >= '0' && c <= '9'))) return NULL;
  }
  char *name = malloc(len + 1);
  if (name) { memcpy(name, base, len); name[len] = 0; }
  return name;
}

/* Publish only a fully written class, never replacing an existing file.
 * The temporary file lives in the same directory as the destination. */
static int write_class_file(const char *path, const AirMachineCode *code) {
  size_t dirlen = (size_t)(path_basename(path) - path);
  char *tmp = malloc(dirlen + 64);
  if (!tmp) { errno = ENOMEM; return 0; }
  memcpy(tmp, path, dirlen);
#ifdef _WIN32
  long pid = (long)_getpid();
#else
  long pid = (long)getpid();
#endif
  FILE *out = NULL;
  for (unsigned n=0; n<256; n++) {
    snprintf(tmp + dirlen, 64, ".airc-%ld-%u.tmp", pid, n);
    out = fopen(tmp, "wbx");
    if (out || errno != EEXIST) break;
  }
  int ok = 0;
  if (out) {
    ok = fwrite(code->bytes, 1, code->size, out) == code->size;
    int err = ok ? 0 : errno;
    if (fclose(out) && ok) { err = errno; ok = 0; }
    if (ok) {
#ifdef _WIN32
      /* Windows CRT rename refuses an existing destination. */
      ok = rename(tmp, path) == 0;
#else
      ok = link(tmp, path) == 0;
#endif
      if (!ok) err = errno;
    }
#ifdef _WIN32
    if (!ok)
#endif
      remove(tmp);
    if (!ok) errno = err;
  }
  free(tmp);
  return ok;
}

static char *read_source(FILE *in, size_t *size) {
  size_t cap = 4096;
  char *buffer = malloc(cap);
  if (!buffer) { errno = ENOMEM; return NULL; }
  for (;;) {
    *size += fread(buffer + *size,1,cap - *size,in);
    if (ferror(in)) { free(buffer); errno = EIO; return NULL; }
    if (feof(in)) return buffer;
    if (*size != cap) continue;
    if (cap >= AIR_TEXT_MAX_BYTES + 1U) {
      free(buffer); errno = EFBIG; return NULL;
    }
    cap *= 2;
    if (cap > AIR_TEXT_MAX_BYTES + 1U) cap = AIR_TEXT_MAX_BYTES + 1U;
    char *next = realloc(buffer,cap);
    if (!next) { free(buffer); errno = ENOMEM; return NULL; }
    buffer = next;
  }
}

/* Keep this exhaustively switched on AirRelocKind: a new kind must not fall
 * back to a positional table entry (or index past the end of one) silently. */
static const char *reloc_kind_name(AirRelocKind kind) {
  switch (kind) {
  case AIR_RELOC_X64_DATA:       return "x64-data";
  case AIR_RELOC_X64_SHORT_ADDR:  return "x64-short-addr";
  case AIR_RELOC_X64_SHORT_CALL:  return "x64-short-call";
  case AIR_RELOC_AARCH64_REL:     return "aarch64-relative";
  case AIR_RELOC_RV64_REL:        return "rv64-relative";
  case AIR_RELOC_RAW:            return "raw";
  case AIR_RELOC_WASM_I64:        return "wasm-i64-leb";
  case AIR_RELOC_WASM_FUNC:       return "wasm-func";
  case AIR_RELOC_WASM_GLOBAL:     return "wasm-global";
  case AIR_RELOC_WASM_MEMADDR:    return "wasm-memaddr";
  case AIR_RELOC_WASM_TABLE:      return "wasm-table";
  case AIR_RELOC_WASM_TYPE:       return "wasm-type";
  case AIR_RELOC_E2K_LITERAL64:   return "e2k-literal64";
  case AIR_RELOC_S390X_REL:       return "s390x-relative";
  case AIR_RELOC_X64_ABS32:       return "x64-abs32";
  case AIR_RELOC_X64_ABS32S:      return "x64-abs32s";
  case AIR_RELOC_X64_TLSGD:       return "x64-tlsgd";
  }
  return "unknown";
}

static int write_relocs(FILE *out, const char *target, const AirRelocs *relocs) {
  if (fprintf(out,"air-relocs 1 %s\n",target) < 0) return 0;
  for (size_t i=0;i<relocs->count;i++) {
    const AirReloc *r = &relocs->items[i];
    if (fprintf(out,"%s %u %u %lld %u\n",reloc_kind_name(r->kind),r->site,r->id,
                (long long)r->addend,r->count) < 0) return 0;
  }
  return 1;
}

static uint8_t *read_limited(FILE *in, size_t max_bytes, size_t *size) {
  size_t cap = 4096;
  if (cap > max_bytes + 1U) cap = max_bytes + 1U;
  uint8_t *buffer = malloc(cap);
  if (!buffer) { errno = ENOMEM; return NULL; }
  *size = 0;
  for (;;) {
    *size += fread(buffer + *size, 1, cap - *size, in);
    if (ferror(in)) { free(buffer); errno = EIO; return NULL; }
    if (feof(in)) return buffer;
    if (*size != cap) continue;
    if (cap >= max_bytes + 1U) {
      free(buffer); errno = EFBIG; return NULL;
    }
    cap *= 2;
    if (cap > max_bytes + 1U) cap = max_bytes + 1U;
    uint8_t *next = realloc(buffer, cap);
    if (!next) { free(buffer); errno = ENOMEM; return NULL; }
    buffer = next;
  }
}

static int parse_u64_strict(const char *s, int allow_hex_and_neg, uint64_t *out) {
  if (!s || !*s) return 0;
  if (s[0] == '+') return 0;
  int neg = 0;
  if (s[0] == '-') {
    if (!allow_hex_and_neg || !s[1]) return 0;
    neg = 1;
    ++s;
  }
  int base = 10;
  if (allow_hex_and_neg && !neg && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
    if (!s[2]) return 0;
    base = 16;
    s += 2;
  }
  if (s[0] < '0' || (base == 10 && s[0] > '9') ||
      (base == 16 && !((s[0] >= '0' && s[0] <= '9') ||
                       (s[0] >= 'a' && s[0] <= 'f') ||
                       (s[0] >= 'A' && s[0] <= 'F'))))
    return 0;
  errno = 0;
  char *end = NULL;
  unsigned long long v = strtoull(s, &end, base);
  if (errno || !end || *end) return 0;
  if (neg) {
    if (v > (unsigned long long)INT64_MAX + 1ULL) return 0;
    *out = (uint64_t)0 - (uint64_t)v;
  } else {
    *out = (uint64_t)v;
  }
  return 1;
}

static int is_bundle_bytes(const uint8_t *bytes, size_t size) {
  static const uint8_t magic[] = {'A','I','R','B','C',13,10,26};
  return size >= 16 && !memcmp(bytes, magic, sizeof magic) &&
         bytes[8] == 1 && bytes[9] == 0 &&
         bytes[10] == 2 && bytes[11] == 0 &&
         bytes[12] == 3 && bytes[13] == 0;
}

/* AIR text is NUL-free; anything else is treated as bytecode so binary
 * inputs still get bytecode diagnostics. */
static int looks_like_text(const uint8_t *bytes, size_t size) {
  size_t n = size < 512 ? size : 512;
  for (size_t i = 0; i < n; ++i)
    if (bytes[i] == 0) return 0;
  return 1;
}

static const char *interpret_status_name(AirInterpretStatus status) {
  return air_interpret_status_name(status);
}

static int write_exclusive_bytes(const char *path, const uint8_t *bytes, size_t size) {
  FILE *out = fopen(path, "wbx");
  int created = out != NULL;
  int ok = 0;
  if (out) {
    ok = fwrite(bytes, 1, size, out) == size;
    if (fclose(out)) ok = 0;
  }
  if (!ok) {
    fprintf(stderr, "airc: cannot write %s: %s\n", path, strerror(errno));
    if (created) remove(path);
  }
  return ok;
}

static uint8_t *read_bytecode_file(const char *path, size_t *size) {
  FILE *in = fopen(path, "rb");
  if (!in) { perror(path); return NULL; }
  uint8_t *bytes = read_limited(in, AIR_BYTECODE_MAX_BYTES, size);
  int saved_errno = errno;
  fclose(in);
  if (!bytes) {
    fprintf(stderr, "%s: %s\n", path, saved_errno == EFBIG ?
            "bytecode exceeds size limit" : strerror(saved_errno));
  }
  return bytes;
}

static int cmd_emit_bc(int argc, char **argv) {
  size_t guest_bytes = 0;
  int have_guest = 0;
  int i = 2;
  if (i < argc && !strcmp(argv[i], "--guest-bytes")) {
    uint64_t val = 0;
    if (i + 1 >= argc || !parse_u64_strict(argv[i + 1], 0, &val) ||
        !val || val > AIR_BYTECODE_MAX_GUEST_BYTES) {
      fprintf(stderr, "airc: --guest-bytes requires a decimal integer in 1..%u\n",
              (unsigned)AIR_BYTECODE_MAX_GUEST_BYTES);
      return 2;
    }
    guest_bytes = (size_t)val;
    have_guest = 1;
    i += 2;
  }
  if (argc - i != 2) {
    fputs("usage: airc emit-bc [--guest-bytes N] INPUT OUTPUT\n", stderr);
    return 2;
  }
  const char *path = argv[i];
  const char *out_path = argv[i + 1];
  FILE *in = fopen(path, "rb");
  if (!in) { perror(path); return 1; }
  size_t size = 0;
  char *source = read_source(in, &size);
  int saved_errno = errno;
  fclose(in);
  if (!source) {
    fprintf(stderr, "%s: %s\n", path, saved_errno == EFBIG ?
            "source exceeds AIR text size limit" : strerror(saved_errno));
    return 1;
  }
  AirTextError terr = {0};
  AirTextProgram *p = air_text_parse(source, size, &terr);
  free(source);
  if (!p) {
    fprintf(stderr, "%s:%u: %s\n", path, terr.line, terr.message);
    return 1;
  }
  AirBytecodeBuffer buf = {0};
  AirBytecodeError berr = {0};
  AirBytecodeStatus st = have_guest
      ? air_bytecode_encode_memory(air_text_function(p), guest_bytes, &buf, &berr)
      : air_bytecode_encode(air_text_function(p), &buf, &berr);
  air_text_free(p);
  if (st != AIR_BYTECODE_OK) {
    fprintf(stderr, "airc: %s: %s\n", path, berr.message ? berr.message : "bytecode encode failed");
    air_bytecode_buffer_dispose(&buf);
    return 1;
  }
  int ok = write_exclusive_bytes(out_path, buf.bytes, buf.size);
  air_bytecode_buffer_dispose(&buf);
  return !ok;
}

static void print_bc_error(const char *path, const AirBytecodeError *berr) {
  const char *msg = berr->message ? berr->message : "invalid AIRBC";
  if (berr->offset != SIZE_MAX)
    fprintf(stderr, "%s: offset %zu: %s\n", path, berr->offset, msg);
  else
    fprintf(stderr, "%s: %s\n", path, msg);
}

static int cmd_check_bc(int argc, char **argv) {
  if (argc != 3) {
    fputs("usage: airc check-bc INPUT\n", stderr);
    return 2;
  }
  const char *path = argv[2];
  size_t size = 0;
  uint8_t *bytes = read_bytecode_file(path, &size);
  if (!bytes) return 1;
  AirBytecodeError berr = {0};
  int ok = 0;
  if (is_bundle_bytes(bytes, size)) {
    AirScalarBundle *b = air_bytecode_bundle_decode(bytes, size, &berr);
    if (b) { ok = 1; air_scalar_bundle_free(b); }
  } else {
    AirBytecodeProgram *p = air_bytecode_decode(bytes, size, &berr);
    if (p) { ok = 1; air_bytecode_program_free(p); }
  }
  free(bytes);
  if (!ok) {
    print_bc_error(path, &berr);
    return 1;
  }
  return 0;
}

static int cmd_run_bc(int argc, char **argv) {
  uint64_t fuel = 1000000;
  int allow_jit = 0;
  int have_entry = 0;
  unsigned entry = 0;
  int have_depth = 0;
  unsigned max_depth = AIR_SCALAR_BUNDLE_MAX_DEPTH;
  int i = 2;
  while (i < argc) {
    if (!strcmp(argv[i], "--")) { ++i; break; }
    if (!strcmp(argv[i], "--fuel")) {
      if (i + 1 >= argc || !parse_u64_strict(argv[i + 1], 0, &fuel)) {
        fputs("airc: --fuel requires an unsigned 64-bit decimal integer\n", stderr);
        return 2;
      }
      i += 2;
    } else if (!strcmp(argv[i], "--allow-host-jit")) {
      allow_jit = 1;
      ++i;
    } else if (!strcmp(argv[i], "--entry")) {
      uint64_t val = 0;
      if (i + 1 >= argc || !parse_u64_strict(argv[i + 1], 0, &val) ||
          val >= AIR_SCALAR_BUNDLE_MAX_FUNCS) {
        fprintf(stderr, "airc: --entry requires a decimal integer in 0..%u\n",
                (unsigned)AIR_SCALAR_BUNDLE_MAX_FUNCS - 1u);
        return 2;
      }
      entry = (unsigned)val;
      have_entry = 1;
      i += 2;
    } else if (!strcmp(argv[i], "--max-depth")) {
      uint64_t val = 0;
      if (i + 1 >= argc || !parse_u64_strict(argv[i + 1], 0, &val) ||
          !val || val > AIR_SCALAR_BUNDLE_MAX_DEPTH) {
        fprintf(stderr, "airc: --max-depth requires a decimal integer in 1..%u\n",
                (unsigned)AIR_SCALAR_BUNDLE_MAX_DEPTH);
        return 2;
      }
      max_depth = (unsigned)val;
      have_depth = 1;
      i += 2;
    } else if (argv[i][0] == '-' && argv[i][1] == '-') {
      fprintf(stderr, "airc: unknown run-bc option '%s'\n", argv[i]);
      return 2;
    } else {
      break;
    }
  }
  if (i >= argc) {
    fputs("usage: airc run-bc [--fuel N] [--allow-host-jit] [--entry N] [--max-depth N] INPUT [ARG ...]\n", stderr);
    return 2;
  }
  const char *path = argv[i++];
  size_t run_argc = (size_t)(argc - i);
  uint64_t *run_args = NULL;
  if (run_argc) {
    run_args = calloc(run_argc, sizeof *run_args);
    if (!run_args) { perror("airc"); return 1; }
    for (size_t j = 0; j < run_argc; ++j) {
      if (!parse_u64_strict(argv[i + (int)j], 1, &run_args[j])) {
        fprintf(stderr, "airc: invalid integer argument '%s'\n", argv[i + (int)j]);
        free(run_args);
        return 2;
      }
    }
  }
  size_t size = 0;
  uint8_t *bytes = read_bytecode_file(path, &size);
  if (!bytes) { free(run_args); return 1; }
  AirBytecodeError berr = {0};
  AirInterpretStatus st = AIR_INTERPRET_INVALID;
  uint64_t result = 0;
  if (is_bundle_bytes(bytes, size)) {
    if (allow_jit) {
      fputs("airc: --allow-host-jit is not supported for AIRBC 1.2 bundles\n", stderr);
      free(bytes); free(run_args);
      return 2;
    }
    AirScalarBundle *b = air_bytecode_bundle_decode(bytes, size, &berr);
    free(bytes);
    if (!b) { print_bc_error(path, &berr); free(run_args); return 1; }
    st = air_scalar_bundle_run(b, entry, run_args, run_argc, fuel, max_depth, &result, NULL);
    air_scalar_bundle_free(b);
  } else {
    if (have_entry || have_depth) {
      fputs("airc: --entry and --max-depth require an AIRBC 1.2 bundle\n", stderr);
      free(bytes); free(run_args);
      return 2;
    }
    AirBytecodeProgram *p = air_bytecode_decode(bytes, size, &berr);
    free(bytes);
    if (!p) { print_bc_error(path, &berr); free(run_args); return 1; }
    AirBytecodeRunMode mode = allow_jit ? AIR_BYTECODE_ALLOW_HOST_JIT : AIR_BYTECODE_INTERPRET_ONLY;
    st = air_bytecode_run(p, run_args, run_argc, fuel, mode, &result, NULL);
    air_bytecode_program_free(p);
  }
  free(run_args);
  if (st != AIR_INTERPRET_OK) {
    fprintf(stderr, "airc: %s: %s\n", path, interpret_status_name(st));
    return 1;
  }
  printf("%" PRIu64 "\n", result);
  return 0;
}

static int cmd_vm_run(int argc, char **argv) {
  const char *entry_name = NULL;
  unsigned entry_idx = 0;
  int have_entry_idx = 0;
  AirVmExecMode mode = AIR_VM_MODE_AUTO;
  size_t mem_mb = AIR_VM_DEFAULT_MEM_BYTES / (1024u * 1024u);
  uint64_t fuel = 0; /* 0 = unlimited in Profile 4 */
  int i = 2;

  while (i < argc) {
    const char *arg = argv[i];
    if (!strcmp(arg, "--")) { ++i; break; }
    if (!strncmp(arg, "--entry=", 8)) {
      const char *val = arg + 8;
      uint64_t num = 0;
      if (parse_u64_strict(val, 0, &num) && num < AIR_SCALAR_BUNDLE_MAX_FUNCS) {
        entry_idx = (unsigned)num;
        have_entry_idx = 1;
      } else if (*val) {
        entry_name = val;
      } else {
        fputs("airc: --entry requires a function index or symbol name\n", stderr);
        return 2;
      }
      ++i;
    } else if (!strcmp(arg, "--entry")) {
      if (i + 1 >= argc || !*argv[i + 1]) {
        fputs("airc: --entry requires a function index or symbol name\n", stderr);
        return 2;
      }
      const char *val = argv[i + 1];
      uint64_t num = 0;
      if (parse_u64_strict(val, 0, &num) && num < AIR_SCALAR_BUNDLE_MAX_FUNCS) {
        entry_idx = (unsigned)num;
        have_entry_idx = 1;
      } else {
        entry_name = val;
      }
      i += 2;
    } else if (!strcmp(arg, "--jit")) {
      mode = AIR_VM_MODE_JIT;
      ++i;
    } else if (!strcmp(arg, "--interpret")) {
      mode = AIR_VM_MODE_INTERPRET;
      ++i;
    } else if (!strncmp(arg, "--mem-mb=", 9)) {
      uint64_t mb = 0;
      if (!parse_u64_strict(arg + 9, 0, &mb) || !mb || mb > 4096u) {
        fputs("airc: --mem-mb requires an integer in 1..4096\n", stderr);
        return 2;
      }
      mem_mb = (size_t)mb;
      ++i;
    } else if (!strcmp(arg, "--mem-mb")) {
      uint64_t mb = 0;
      if (i + 1 >= argc || !parse_u64_strict(argv[i + 1], 0, &mb) || !mb || mb > 4096u) {
        fputs("airc: --mem-mb requires an integer in 1..4096\n", stderr);
        return 2;
      }
      mem_mb = (size_t)mb;
      i += 2;
    } else if (!strncmp(arg, "--fuel=", 7)) {
      if (!parse_u64_strict(arg + 7, 0, &fuel)) {
        fputs("airc: --fuel requires an unsigned 64-bit decimal integer\n", stderr);
        return 2;
      }
      ++i;
    } else if (!strcmp(arg, "--fuel")) {
      if (i + 1 >= argc || !parse_u64_strict(argv[i + 1], 0, &fuel)) {
        fputs("airc: --fuel requires an unsigned 64-bit decimal integer\n", stderr);
        return 2;
      }
      i += 2;
    } else if (arg[0] == '-' && arg[1] == '-') {
      fprintf(stderr, "airc: unknown vm-run option '%s'\n", arg);
      return 2;
    } else {
      break;
    }
  }

  if (i >= argc) {
    fputs("usage: airc vm-run <bundle.airbc|program.air> [--entry=<fn>] [--jit|--interpret] [--mem-mb=<N>] [--fuel=<N>] [ARG ...]\n", stderr);
    return 2;
  }

  const char *path = argv[i++];
  size_t run_argc = (size_t)(argc - i);
  uint64_t *run_args = NULL;
  if (run_argc) {
    run_args = calloc(run_argc, sizeof *run_args);
    if (!run_args) { perror("airc"); return 1; }
    for (size_t j = 0; j < run_argc; ++j) {
      if (!parse_u64_strict(argv[i + (int)j], 1, &run_args[j])) {
        fprintf(stderr, "airc: invalid integer argument '%s'\n", argv[i + (int)j]);
        free(run_args);
        return 2;
      }
    }
  }

  size_t size = 0;
  uint8_t *bytes = read_bytecode_file(path, &size);
  if (!bytes) { free(run_args); return 1; }

  AirVmConfig cfg = {
    .mem_bytes = mem_mb * 1024u * 1024u,
    .mode = mode
  };
  AirInterpretStatus vm_err = AIR_INTERPRET_OK;
  AirBcVm *vm = air_vm_create(&cfg, &vm_err);
  if (!vm) {
    fprintf(stderr, "airc: cannot initialize VM: %s\n", interpret_status_name(vm_err));
    free(bytes); free(run_args);
    return 1;
  }

  AirBytecodeError berr = {0};
  AirScalarBundle *bundle = NULL;
  AirBytecodeProgram *prog = NULL;
  AirTextProgram *text = NULL;
  AirInterpretStatus st = AIR_INTERPRET_INVALID;

  if (is_bundle_bytes(bytes, size)) {
    bundle = air_bytecode_bundle_decode(bytes, size, &berr);
    free(bytes);
    if (!bundle) {
      print_bc_error(path, &berr);
      air_vm_free(vm); free(run_args);
      return 1;
    }
    st = air_vm_load_bundle(vm, bundle);
  } else if (size < 8 || (memcmp(bytes, "AIRBC\r\n\x1a", 8) != 0 &&
                         looks_like_text(bytes, size))) {
    /* Any non-AIRBC input is AIR text, including the headerless AIR 3 form
     * that air_text_parse accepts. This is the only input that can carry
     * memory, atomic and try/longjmp operations; the profile 1-3 wire
     * formats cannot. */
    AirTextError terr = {0};
    text = air_text_parse((const char *)bytes, size, &terr);
    free(bytes);
    if (!text) {
      fprintf(stderr, "%s:%u: %s\n", path, terr.line, terr.message);
      air_vm_free(vm); free(run_args);
      return 1;
    }
    st = air_vm_add_function(vm, air_text_function(text), "main", NULL, AIR_U64, NULL);
  } else {
    prog = air_bytecode_decode(bytes, size, &berr);
    free(bytes);
    if (!prog) {
      print_bc_error(path, &berr);
      air_vm_free(vm); free(run_args);
      return 1;
    }
    const AirFunction *fn = air_bytecode_guest_function(prog);
    size_t guest = air_bytecode_guest_size(prog);
    if (!fn || guest > vm->mem_size) {
      fprintf(stderr, "airc: guest bytecode needs %zu bytes but the VM has %zu\n",
              guest, vm ? vm->mem_size : (size_t)0);
      air_bytecode_program_free(prog);
      air_vm_free(vm); free(run_args);
      return 1;
    }
    st = air_vm_add_function(vm, fn, "main", NULL, AIR_U64, NULL);
  }

  if (st == AIR_INTERPRET_OK && entry_name && !have_entry_idx) {
    int found = air_vm_find_function(vm, entry_name);
    if (found < 0) {
      fprintf(stderr, "airc: %s: entry function '%s' not found\n", path, entry_name);
      st = AIR_INTERPRET_INVALID;
    } else {
      entry_idx = (unsigned)found;
    }
  }

  uint64_t result = 0;
  if (st == AIR_INTERPRET_OK)
    st = air_vm_exec(vm, entry_idx, run_args, run_argc, fuel, &result, NULL);

  char diagnostic[192] = {0};
  if (vm) {
    const char *detail = air_vm_diagnostic(vm);
    if (detail && *detail)
      snprintf(diagnostic, sizeof diagnostic, "%s", detail);
  }
  air_vm_free(vm);
  air_scalar_bundle_free(bundle);
  air_bytecode_program_free(prog);
  air_text_free(text);
  free(run_args);

  if (st != AIR_INTERPRET_OK) {
    fprintf(stderr, "airc: %s: %s\n", path, interpret_status_name(st));
    if (diagnostic[0]) fprintf(stderr, "airc: %s\n", diagnostic);
    return 1;
  }
  printf("%" PRIu64 "\n", result);
  return 0;
}

int main(int argc, char **argv) {
  const char *targets[] = {"x64-sysv","x64-win64","aarch64","rv64","wasm64","wasm32","wasm64-aux","e2k","s390x"};
  /* Strip the driver-level ABI option before the positional grammar below.
   * The specification is parsed once for the whole invocation. */
  char *filtered[16];
  int nfiltered = 0;
  const char *abi_spec = NULL;
  filtered[nfiltered++] = argc ? argv[0] : (char *)"airc";
  for (int i = 1; i < argc; i++) {
    if (!strncmp(argv[i], "--air-abi=", 10)) { abi_spec = argv[i] + 10; continue; }
    if (!strcmp(argv[i], "--air-abi")) {
      if (i + 1 >= argc) { fputs("airc: --air-abi needs a specification\n", stderr); return 2; }
      abi_spec = argv[++i];
      continue;
    }
    if (nfiltered >= (int)(sizeof filtered / sizeof *filtered)) {
      fputs("airc: too many arguments\n", stderr);
      return 2;
    }
    filtered[nfiltered++] = argv[i];
  }
  argv = filtered;
  argc = nfiltered;
  if (argc == 2 && !strcmp(argv[1],"opcodes")) {
    for (unsigned i=0;i<AIR_OP_COUNT;i++) printf("op %s\n",air_opcode_name((AirOp)i));
    for (unsigned i=0;i<AIR_EXIT_COUNT;i++) printf("exit %s\n",air_exit_name((AirExit)i));
    return 0;
  }
  if (argc >= 2 && !strcmp(argv[1], "emit-bc")) return cmd_emit_bc(argc, argv);
  if (argc >= 2 && !strcmp(argv[1], "check-bc")) return cmd_check_bc(argc, argv);
  if (argc >= 2 && !strcmp(argv[1], "run-bc")) return cmd_run_bc(argc, argv);
  if (argc >= 2 && !strcmp(argv[1], "vm-run")) return cmd_vm_run(argc, argv);
  int check = argc == 3 && !strcmp(argv[1],"check");
  int emit = argc == 5 && !strcmp(argv[1],"emit");
  int emit_reloc = argc == 6 && !strcmp(argv[1],"emit-reloc");
  if (!check && !emit && !emit_reloc) {
    fputs("usage: airc opcodes\n"
          "       airc check [--air-abi=SPEC] INPUT\n"
          "       airc emit [--air-abi=SPEC] {x64-sysv|x64-win64|aarch64|rv64|wasm64|wasm32|wasm64-aux|e2k|s390x} INPUT OUTPUT\n"
          "       airc emit [--air-abi=SPEC] {jvm|jvm-unsafe} INPUT CLASS.class\n"
          "       airc emit-reloc [--air-abi=SPEC] TARGET INPUT OUTPUT RELOCS\n"
          "       airc emit-bc [--guest-bytes N] INPUT OUTPUT\n"
          "       airc check-bc INPUT\n"
          "       airc run-bc [--fuel N] [--allow-host-jit] [--entry N] [--max-depth N] INPUT [ARG ...]\n"
          "       airc vm-run <bundle.airbc|program.air> [--entry=<fn>] [--jit|--interpret] [--mem-mb=<N>] [--fuel=<N>] [ARG ...]\n",stderr);
    return 2;
  }
  unsigned t = 0;
  int jvm_unsafe = !check && !strcmp(argv[2], "jvm-unsafe");
  int jvm = jvm_unsafe || (!check && !strcmp(argv[2], "jvm"));
  if (jvm && emit_reloc) {
    fprintf(stderr,"airc: JVM classes have no relocation sidecar; use emit %s\n",argv[2]);
    return 2;
  }
  if (!check && !jvm) {
    while (t < AIR_ARRAY_COUNT(targets) && strcmp(argv[2],targets[t])) t++;
    if (t == AIR_ARRAY_COUNT(targets)) {
      fprintf(stderr,"airc: unknown target '%s'\n",argv[2]);
      return 2;
    }
  }
  /* ABI selection is a driver contract: parse once and install it as the
   * invocation scope so every function compiled here inherits it. Invalid
   * specifications never reach code generation. */
  if (abi_spec) {
    AirAbiArch arch = AIR_ARCH_X86_64;
    if (!check && !jvm) {
      switch ((AirTarget)t) {
      case AIR_TARGET_X64_SYSV: case AIR_TARGET_X64_WIN64: arch = AIR_ARCH_X86_64; break;
      case AIR_TARGET_AARCH64: arch = AIR_ARCH_AARCH64; break;
      case AIR_TARGET_RV64: arch = AIR_ARCH_RV64; break;
      case AIR_TARGET_S390X: arch = AIR_ARCH_S390X; break;
      case AIR_TARGET_E2K: arch = AIR_ARCH_E2K; break;
      case AIR_TARGET_WASM32: arch = AIR_ARCH_WASM32; break;
      case AIR_TARGET_WASM64: case AIR_TARGET_WASM64_AUX: arch = AIR_ARCH_WASM64; break;
      default: break;
      }
    }
    char abi_err[256];
    if (air_abi_push_spec(abi_spec, arch, 0, abi_err, sizeof abi_err) != 0) {
      fprintf(stderr, "airc: invalid --air-abi '%s': %s\n", abi_spec,
              abi_err[0] ? abi_err : "invalid specification");
      return 2;
    }
  }
  const char *path = argv[check ? 2 : 3];
  FILE *in = fopen(path,"rb");
  if (!in) { perror(path); return 1; }
  size_t size = 0;
  char *source = read_source(in,&size);
  int saved_errno = errno;
  fclose(in);
  if (!source) {
    fprintf(stderr,"%s: %s\n",path,saved_errno == EFBIG ?
            "source exceeds AIR text size limit" : strerror(saved_errno));
    return 1;
  }
  AirTextError error;
  AirTextProgram *p = air_text_parse(source,size,&error);
  free(source);
  if (!p) {
    fprintf(stderr,"%s:%u: %s\n",path,error.line,error.message);
    return 1;
  }
  if (check) { air_text_free(p); return 0; }
  AirMachineCode code = {0};
  AirRelocs relocs = {0};
  AirCompileError diagnostic = {0};
  int compiled;
  const char *target = argv[2];
  if (jvm) {
    errno = 0;
    char *class_name = jvm_class_name(argv[4]);
    if (!class_name) {
      if (errno == ENOMEM) perror("airc");
      else fprintf(stderr,"airc: JVM output needs an ASCII class name followed by .class: %s\n",argv[4]);
      air_text_free(p);
      return 1;
    }
    int (*compile)(const AirFunction *, const char *, const char *,
                   AirMachineCode *, AirCompileError *) =
        jvm_unsafe ? air_compile_jvm_unsafe : air_compile_jvm;
    compiled = compile(air_text_function(p),class_name,air_text_name(p),&code,&diagnostic);
    free(class_name);
  } else {
    compiled = air_compile_detailed((AirTarget)t,air_text_function(p),&code,&relocs,&diagnostic);
  }
  air_text_free(p);
  if (!compiled) {
    const char *message=diagnostic.message ? diagnostic.message : "code generation failed";
    if (diagnostic.line) fprintf(stderr,"%s:%u: %s (%s)\n",path,diagnostic.line,message,target);
    else fprintf(stderr,"airc: %s (%s)\n",message,target);
    return 1;
  }
  if (jvm) {
    int ok = write_class_file(argv[4],&code);
    if (!ok) fprintf(stderr,"airc: cannot write %s: %s\n",argv[4],strerror(errno));
    air_machine_code_dispose(&code);
    return !ok;
  }
  if (!emit_reloc && relocs.count) {
    fputs("airc: unresolved relocations; use emit-reloc\n",stderr);
    air_relocs_dispose(&relocs);
    air_machine_code_dispose(&code);
    return 1;
  }
  FILE *out = fopen(argv[4],"wbx");
  int created = out != NULL;
  int ok = 0;
  if (out) {
    ok = fwrite(code.bytes,1,code.size,out) == code.size;
    if (fclose(out)) ok = 0;
  }
  if (!ok) {
    fprintf(stderr,"airc: cannot write %s: %s\n",argv[4],strerror(errno));
    if (created) remove(argv[4]);
  } else if (emit_reloc) {
    FILE *sidecar = fopen(argv[5],"wbx");
    int sidecar_created = sidecar != NULL;
    ok = sidecar && write_relocs(sidecar,targets[t],&relocs);
    if (sidecar && fclose(sidecar)) ok = 0;
    if (!ok) {
      fprintf(stderr,"airc: cannot write %s: %s\n",argv[5],strerror(errno));
      if (sidecar_created) remove(argv[5]);
      remove(argv[4]);
    }
  }
  air_relocs_dispose(&relocs);
  air_machine_code_dispose(&code);
  return !ok;
}
