/* Compile with the real CIR authoring, full merge and wire-format modules.
 * Deliberately use equal spellings at different addresses across the units. */
#include "cir_full_lto.h"
#include "cir_full_artifact.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(expr) do { if (!(expr)) { \
  fprintf(stderr, "line %d: %s\n", __LINE__, #expr); return 1; \
} } while (0)

int main(void) {
  CirModule a={.lto=true}, b={.lto=true}, out={0};
  char first[80][24], second[80][24];
  for (int i=0;i<80;i++) {
    snprintf(first[i],sizeof first[i],"symbol_%d",i);
    snprintf(second[i],sizeof second[i],"symbol_%d",i+40);
    cir_add_visibility(&a,(CirVisibility){first[i],FE_VIS_DEFAULT,false},(SrcLoc){0});
    cir_add_visibility(&b,(CirVisibility){second[i],FE_VIS_DEFAULT,false},(SrcLoc){0});
  }
  CirModule *units[]={&a,&b};
  size_t inlined=1;
  CHECK(!cir_full_merge(&out,units,2,NULL,NULL,&inlined));
  CHECK(!inlined && out.nvisibility==120);
  CHECK(out.visibility_slots && out.visibility_slots!=a.visibility_slots &&
        out.visibility_slots!=b.visibility_slots);
  for (int i=0;i<120;i++) {
    char name[24]; snprintf(name,sizeof name,"symbol_%d",i);
    CHECK(cir_symbol_visibility(&out,name)==out.visibility+i);
    CHECK(!!cir_symbol_visibility(&a,name)==(i<80));
    CHECK(!!cir_symbol_visibility(&b,name)==(i>=40));
  }

  FILE *fp=tmpfile();
  CHECK(fp && !cir_full_artifact_write(fp,&out) && !fflush(fp));
  long end=ftell(fp);
  CHECK(end>0 && !fseek(fp,0,SEEK_SET));
  size_t len=(size_t)end;
  unsigned char *bytes=malloc(len);
  CHECK(bytes && fread(bytes,1,len,fp)==len);
  fclose(fp);
  CirFullArtifact u={0};
  CHECK(!cir_full_artifact_read(bytes,len,&u));
  free(bytes);
  CHECK(u.module.nvisibility==120 && !u.module.visibility_slots && !u.module.visibility_slots_cap);
  for (size_t i=0;i<out.nvisibility;i++)
    CHECK(cir_symbol_visibility(&u.module,out.visibility[i].name)==u.module.visibility+i);
  CHECK(!cir_symbol_visibility(&u.module,"missing"));
  cir_full_artifact_dispose(&u);
  free(a.visibility_slots);free(a.visibility);
  free(b.visibility_slots);free(b.visibility);
  free(out.visibility_slots);free(out.visibility);free(out.fns);
  return 0;
}
