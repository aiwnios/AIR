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

int main(int argc, char **argv) {
  const char *targets[] = {"x64-sysv","x64-win64","aarch64","rv64"};
  int check = argc == 3 && !strcmp(argv[1],"check");
  int emit = argc == 5 && !strcmp(argv[1],"emit");
  if (!check && !emit) {
    fputs("usage: airc check INPUT\n"
          "       airc emit {x64-sysv|x64-win64|aarch64|rv64} INPUT OUTPUT\n",stderr);
    return 2;
  }
  unsigned t = 0;
  if (emit) {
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
  int compiled = air_compile((AirTarget)t,air_text_function(p),&code);
  air_text_free(p);
  if (!compiled) {
    fprintf(stderr,"airc: code generation failed for %s\n",targets[t]);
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
  }
  air_machine_code_dispose(&code);
  return !ok;
}
