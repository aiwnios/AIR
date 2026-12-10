/* CLI driver: file I/O and target selection only. */
#include "air/air.h"
#include "air/text.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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
    "x64-data","x64-short-addr","x64-short-call","aarch64-relative","rv64-relative","raw","wasm-i64-leb"};
  if (fprintf(out,"air-relocs 1 %s\n",target) < 0) return 0;
  for (size_t i=0;i<relocs->count;i++) {
    const AirReloc *r = &relocs->items[i];
    if (fprintf(out,"%s %u %u %lld %u\n",kind[r->kind],r->site,r->id,
                (long long)r->addend,r->count) < 0) return 0;
  }
  return 1;
}

int main(int argc, char **argv) {
  const char *targets[] = {"x64-sysv","x64-win64","aarch64","rv64","wasm64","wasm32","wasm64-aux"};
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
          "       airc emit {x64-sysv|x64-win64|aarch64|rv64|wasm64|wasm32|wasm64-aux} INPUT OUTPUT\n"
          "       airc emit-reloc TARGET INPUT OUTPUT RELOCS\n",stderr);
    return 2;
  }
  unsigned t = 0;
  if (!check) {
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
  int compiled = air_compile_detailed((AirTarget)t,air_text_function(p),&code,&relocs,&diagnostic);
  air_text_free(p);
  if (!compiled) {
    const char *message=diagnostic.message ? diagnostic.message : "code generation failed";
    if (diagnostic.line) fprintf(stderr,"%s:%u: %s (%s)\n",path,diagnostic.line,message,targets[t]);
    else fprintf(stderr,"airc: %s (%s)\n",message,targets[t]);
    return 1;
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
