#include "abi.h"

static V4F left = {1,2,3,4};
static V4F right = {5,6,7,8};
static Transform volatile indirect = transform;

static int equals(V4F a,float x,float y,float z,float w) {
  return a[0]==x && a[1]==y && a[2]==z && a[3]==w;
}

int main(void) {
  V4F x = transform(11,left,12,13,right,14);
  if (!equals(x,13,19,17,22) || !equals(left,1,2,3,4)) return 1;
  if (!equals(indirect(11,left,12,13,right,14),13,19,17,22)) return 2;
  struct Single record = single((struct Single){.vector = right});
  if (!equals(record.vector,5,6,7,13)) return 3;
  union Split u = split((union Split){.lane={1,2,3,4}});
  if (!equals(u.vector,4,2,3,4)) return 4;
  struct Large result = large((struct Large){.marker=17,.vector = left});
  if (result.marker!=21 || !equals(result.vector,1,2,20,4)) return 5;
  x = exhaust(100,101,102,103,104,105,106,11,left,12,right,13,left,14,right,
              15,left,108,right,16);
  if (!equals(x,27,22,37,136)) return 6;
  x = (V4F){1,2};
  if (!equals(x,1,2,0,0)) return 7;
  union Raw { V4F vector; unsigned word[4]; } raw = {.word={0x80000000u,0x7fa12345u,0x7fc00017u,0x3f800000u}};
  union Raw roundtrip = {.vector=identity(raw.vector)};
  for (int i=0;i<4;i++) if (roundtrip.word[i]!=raw.word[i]) return 8;
  if (!equals(named_variadic(left,9,10.0,11L),1,12,14,13)) return 9;
  return 0;
}
