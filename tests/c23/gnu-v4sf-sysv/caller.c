#include "abi.h"

static V4F left = {1,2,3,4};
static V4F right = {5,6,7,8};
static Transform volatile indirect = transform;

static int equals(V4F a,float x,float y,float z,float w) {
  return a[0]==x && a[1]==y && a[2]==z && a[3]==w;
}
static unsigned check_masks(void) {
  for (unsigned n=0;n<257;n++) {
    V16C a,b;
    V8U h,k;
    V4I x,y;
    unsigned ng=0,nh=0,nx=0;
    for (unsigned j=0;j<16;j++){
      a[j]=(char)(n*43+j*53);b[j]=(char)(~n*29+j*7);
      if(a[j]>=b[j])ng|=1u<<j;
    }
    for(unsigned j=0;j<8;j++){
      h[j]=(unsigned short)(n*0x7819u+j*17u);
      k[j]=(unsigned short)(h[j]+!((n>>j)&1u));
      if(h[j]==k[j])nh|=3u<<(2*j);
    }
    for(unsigned j=0;j<4;j++){
      x[j]=(int)(n*0x03150bb1u+j*31u);
      y[j]=(int)((unsigned)x[j]+!((n>>(j+2))&1u));
      if(x[j]==y[j])nx|=15u<<(4*j);
    }
    if(vector_ge(&a,&b)!=ng||vector_eq16(&h,&k)!=nh||vector_eq32(&x,&y)!=nx)return 1;
    struct __attribute__((packed)) {char pad;V2I x;} unaligned={
      .pad=0x5a,.x={0x0706050403020100ll,0x0f0e0d0c0b0a0908ll}};
    V8S p={0x0201,0x0000,0x0605,0x0807,0x0000,0x0c0b,0x0000,0x000f};
    if(vector_builtins(&unaligned.x,&p)!=0xccf3u)return 2;
  }
  return 0;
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
  struct Single wrapped=unnamed_single(0,(struct Single){.vector=left});
  if(!equals(wrapped.vector,1,2,3,4))return 10;
  V2D total=unnamed_vectors(10,1L,(V2D){11,11},2L,(V2D){12,12},3L,(V2D){13,13},
    4L,(V2D){14,14},5L,(V2D){15,15},6L,(V2D){16,16},7L,(V2D){17,17},
    8L,(V2D){18,18},9L,(V2D){19,19},10L,(V2D){20,20});
  if(total[0]!=210||total[1]!=100)return 11;
  unsigned masks=check_masks();
  if(masks)return 11+(int)masks;
  V2I vi={0x0706050403020100ll,0x0f0e0d0c0b0a0908ll}, moved=vector_asm(vi);
  if(moved[0]!=0x000f0e0d0c0b0a09ll||moved[1]!=0x0007060504030201ll)return 14;
  if(vector_asm_mixed(vi,0x88443311ul)!=(0x0706050403020100ul^0x88443311ul))return 15;
  return 0;
}
