#include "holyc_sidecar.h"
#include "../../../runtime/debugger/jit_debug_lifetime.h"
#include <stdio.h>
#include <stdlib.h>

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr,"line %d: %s\n",__LINE__,#expr); return 1; } } while (0)

int main(void) {
  /* Real v2 round-trip, not a second hand-written sidecar parser. The live
   * declaration shape deliberately lists members in the opposite order. */
  AirReflectRegistry source={0}, decoded={0}, bad={0};
  uint32_t i=air_reflect_add_type(&source,"I32",AIR_REFLECT_INTEGER,
      AIR_STORAGE_SIGNED_INTEGER,4,4,32,0);
  uint32_t p=air_reflect_add_type(&source,"CD2I32",AIR_REFLECT_STRUCT,
      AIR_STORAGE_AGGREGATE,8,1,64,0);
  AirReflectMember members[2]={{.name="x",.type_id=i,.byte_size=4,.offset=0,.align=4},
                               {.name="y",.type_id=i,.byte_size=4,.offset=4,.align=4}};
  CHECK(i && p && air_reflect_add_members(&source,p,members,2));
  uint8_t *wire=NULL; size_t len=0;
  CHECK(air_reflect_encode_section(&source,&wire,&len));
  CHECK(!air_reflect_decode_section(&bad,wire,4));
  CHECK(air_reflect_decode_section(&decoded,wire,len));
  AiwnJitLifetimes life={0};
  int a,b,h;
  uintptr_t old=aiwn_jit_life_register(&life,&a,&h);
  uintptr_t other=aiwn_jit_life_register(&life,&b,&h);
  CHECK(old && other && old!=other);
  aiwn_jit_life_retire(&life,&a,0);
  uintptr_t fresh=aiwn_jit_life_register(&life,&a,&h);
  CHECK(fresh && fresh!=old);
  CHECK(!atomic_load((_Atomic uint64_t *)old) && atomic_load((_Atomic uint64_t *)fresh));
  CHECK(atomic_load((_Atomic uint64_t *)other));
  aiwn_jit_life_retire(&life,&h,1);
  CHECK(!atomic_load((_Atomic uint64_t *)fresh) && !atomic_load((_Atomic uint64_t *)other));
  for (unsigned k=3;k<AIWN_JIT_LIFE_CAP;++k) CHECK(aiwn_jit_life_register(&life,&b,&h));
  CHECK(!aiwn_jit_life_register(&life,&a,&h)); /* never wrap or recycle */
  AirdbJitLocalMap v={.live_word=fresh,.magic=AIRDB_JIT_LOCAL_MAGIC,.base=0x1000,.size=80,.lo=16,.hi=40,
    .bytes=8,.name="point",.record="CD2I32",.count=2,.x64_reg=-1,.rbp_disp=-16,
    .fields={{.name="y",.offset=4,.raw=5},{.name="x",.offset=0,.raw=5}}};
  CHECK(airdb_holyc_layout(&decoded,&v));
  CHECK(!airdb_holyc_in_scope(&v,0x0fff)); CHECK(!airdb_holyc_in_scope(&v,0x100f));
  CHECK(airdb_holyc_in_scope(&v,0x1010)); CHECK(airdb_holyc_in_scope(&v,0x1027));
  CHECK(!airdb_holyc_in_scope(&v,0x1028));
  AirdbJitLocalMap q;
#define BAD(change) do { q=v; change; CHECK(!airdb_holyc_layout(&decoded,&q)); } while (0)
  BAD(q.fields[0].offset=0; q.fields[1].offset=4); /* stale, same name & size */
  BAD(q.fields[0].raw=6); /* same size & offsets, changed signedness */
  BAD(q.fields[0].raw=3);
  BAD(q.fields[0].offset=6);
  BAD(q.fields[0].offset=2);
  BAD(q.fields[0].offset=UINT32_MAX);
  BAD(q.fields[0].raw=0);
  BAD(q.fields[1].name[0]='y');
  BAD(q.fields[0].name[0]='z');
  BAD(q.record[0]='X');
  BAD(q.name[0]='\n');
  BAD(memset(q.record,'X',sizeof q.record));
  BAD(q.count=0);
  BAD(q.count=9);
  BAD(q.bytes=7);
  BAD(q.lo=q.hi);
  BAD(q.hi=q.size+1);
  BAD(q.base=UINT64_MAX-q.size+1);
  BAD(q.x64_reg=31);
  BAD(q.live_word=0);
  BAD(q.live_word=17);
#undef BAD
  AirReflectMember *m=&decoded.members[0]; AirReflectMember save=*m;
#define BAD_MEMBER(change) do { *m=save; change; CHECK(!airdb_holyc_layout(&decoded,&v)); } while (0)
  BAD_MEMBER(m->offset=7);
  BAD_MEMBER(m->name="y");
  BAD_MEMBER(m->flags=AIR_REFLECT_MEMBER_BITFIELD);
  BAD_MEMBER(m->bit_width=32);
  BAD_MEMBER(m->type_id=0);
  BAD_MEMBER(m->byte_size=8);
  BAD_MEMBER(m->flags=AIR_REFLECT_MEMBER_UNSIGNED);
#undef BAD_MEMBER
  *m=save;
  CHECK(airdb_holyc_layout(&decoded,&v));
  decoded.types[p-1].kind=AIR_REFLECT_UNION; CHECK(!airdb_holyc_layout(&decoded,&v));
  decoded.types[p-1].kind=AIR_REFLECT_STRUCT;
  decoded.types[i-1].name="CD2I32"; CHECK(!airdb_holyc_layout(&decoded,&v));
  free(wire); air_reflect_free(&decoded); air_reflect_free(&source);
  puts("HolyC record layout, wire, stale sidecar and PC scope checks passed");
  return 0;
}
