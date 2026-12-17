/* CLI driver: file I/O and target selection only. */
#include "air/air.h"
#include "air/text.h"
#include "air/jvm.h"
#include <errno.h>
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

static int write_relocs(FILE *out, const char *target, const AirRelocs *relocs) {
  static const char *const kind[] = {
    "x64-data","x64-short-addr","x64-short-call","aarch64-relative","rv64-relative","raw","wasm-i64-leb","e2k-literal64","s390x-relative"};
  if (fprintf(out,"air-relocs 1 %s\n",target) < 0) return 0;
  for (size_t i=0;i<relocs->count;i++) {
    const AirReloc *r = &relocs->items[i];
    if (fprintf(out,"%s %u %u %lld %u\n",kind[r->kind],r->site,r->id,
                (long long)r->addend,r->count) < 0) return 0;
  }
  return 1;
}

int main(int argc, char **argv) {
  const char *targets[] = {"x64-sysv","x64-win64","aarch64","rv64","wasm64","wasm32","wasm64-aux","e2k","s390x"};
  if (argc == 2 && !strcmp(argv[1],"opcodes")) {
    for (unsigned i=0;i<AIR_OP_COUNT;i++) printf("op %s\n",air_opcode_name((AirOp)i));
    for (unsigned i=0;i<AIR_EXIT_COUNT;i++) printf("exit %s\n",air_exit_name((AirExit)i));
    return 0;
  }
  int check = argc == 3 && !strcmp(argv[1],"check");
  int emit = argc == 5 && !strcmp(argv[1],"emit");
  int emit_reloc = argc == 6 && !strcmp(argv[1],"emit-reloc");
  if (!check && !emit && !emit_reloc) {
    fputs("usage: airc opcodes\n"
          "       airc check INPUT\n"
          "       airc emit {x64-sysv|x64-win64|aarch64|rv64|wasm64|wasm32|wasm64-aux|e2k|s390x} INPUT OUTPUT\n"
          "       airc emit {jvm|jvm-unsafe} INPUT CLASS.class\n"
          "       airc emit-reloc TARGET INPUT OUTPUT RELOCS\n",stderr);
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
