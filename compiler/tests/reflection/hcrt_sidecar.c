/* Exercise the producer as the two real HolyC callbacks use it: completed
 * parse -> live debug row -> save only when the outer build succeeded. */
#include "hcrt_reflect.h"
#include "hc_ir_mirror.h"
#include "reflect_registry.h"
#include "aiwn_hash.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%d: %s\n", __LINE__, #x); return 1; } } while (0)
#define NAME(s) ((uint8_t *)(s))
#define CLASS(k, n) { .base.base.type = HC_HTT_CLASS, .raw_type = (k), .size = (n) }

static int call(int op, HcCHashClass *c, int is_union) {
  int64_t frame[3] = {op, (int64_t)(uintptr_t)c, is_union};
  return (int)AiwnHcrtReflect(frame);
}

int main(void) {
  char dir[] = "/tmp/aiwn-reflect-unit.XXXXXX", path[256];
  CHECK(mkdtemp(dir) != NULL);
  CHECK(snprintf(path, sizeof path, "%s/HCRT2.air.reflect", dir) < (int)sizeof path);
  unsetenv("AIWN_HCRT_REFLECTION");
  CHECK(!AiwnHcrtReflectPath());
  CHECK(setenv("AIWN_HCRT_REFLECTION", path, 1) == 0);
  HcCHashClass u32 = CLASS(RT_U32i, 4), c = CLASS(RT_PTR, 4);
  HcCMemberLst m = {.str = NAME("n"), .member_class = &u32, .size = 4};
  char rootname[] = "TestUnion";
  c.base.base.str = NAME(rootname);
  c.member_lst_and_root = &m; c.member_cnt = 1;
  CHECK(!call(1, &c, 1)); /* declarations before final HCRT compile */
  CHECK(call(0, NULL, 0) && call(1, &c, 1));
  HcCHashClass other = c;
  CHECK(!call(2, &other, 0)); /* same spelling, not the actual live declaration */
  CHECK(call(2, &c, 0) && !call(2, &c, 0));
  HcCHashClass a = c, b = c;
  a.base.base.str = b.base.base.str = NAME("Ambiguous");
  CHECK(call(1, &a, 0) && !call(1, &b, 0) && !call(2, &a, 0));
  b.base.base.str = NAME("BadGraph"); b.member_cnt = 0;
  CHECK(call(1, &b, 0) && !call(2, &b, 0));
  CHECK(access(path, F_OK) != 0); /* no partial output while compiling */
  memset(rootname, 'X', sizeof rootname - 1);
  CHECK(AiwnHcrtReflectSave());
  FILE *f = fopen(path, "rb"); CHECK(f);
  uint8_t bytes[8192]; size_t n = fread(bytes, 1, sizeof bytes, f);
  CHECK(n && n < sizeof bytes && !fclose(f));
  AirReflectRegistry r;
  CHECK(air_reflect_decode_section(&r, bytes, n));
  const AirReflectTypeEntry *t = air_reflect_find_type(&r, "TestUnion");
  CHECK(t && t->kind == AIR_REFLECT_UNION && t->byte_size == 4 &&
        air_reflect_find_member(&r, t->id, "n"));
  CHECK(!air_reflect_find_type(&r, "Ambiguous") && !air_reflect_find_type(&r, "BadGraph"));
  air_reflect_free(&r);
  CHECK(call(0, NULL, 0) && !AiwnHcrtReflectSave());
  f = fopen(path, "rb"); CHECK(f);
  uint8_t again[8192]; CHECK(fread(again, 1, sizeof again, f) == n && !memcmp(again, bytes, n));
  CHECK(!fclose(f)); CHECK(!unlink(path)); CHECK(!rmdir(dir));
  return 0;
}
