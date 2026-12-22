#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

int s8(unsigned char),s16(unsigned short),s32(unsigned),s64(unsigned long long);
int arbitrary(unsigned,int),signed_x(int),volatile_x(unsigned),volatile_count(unsigned);
unsigned unsigned_count(unsigned);
int atomic_count(unsigned),unsigned_narrower(unsigned),extra(unsigned);
int early_exit(unsigned),bottom(unsigned),entered(unsigned,int),escaped(unsigned);
void touch(int *p){*p=9;}

static int count(uint64_t x){
  int n=0;
  for(unsigned k=0;k<64;k++)n+=(x>>k)&1;
  return n;
}

static void same(const char *test,uint64_t x,int actual,int expected){
  if(actual==expected)return;
  fprintf(stderr,"%s(%llx): got %d expected %d\n",test,(unsigned long long)x,actual,expected);
  exit(1);
}

int main(void){
  for(unsigned x=0;x<65536;x++){
    same("u8",x,s8((unsigned char)x),count((unsigned char)x));
    same("u16",x,s16(x),count(x));
  }
  uint64_t x=UINT64_C(0xdd7e103265b471ba);
  for(unsigned k=0;k<65536;k++){
    x^=x<<13;x^=x>>7;x^=x<<17;
    same("u32",x,s32((unsigned)x),count((unsigned)x));
    same("u64",x,s64(x),count(x));
  }
  const uint64_t edge[]={0,1,UINT64_C(1)<<63,UINT64_MAX,UINT64_MAX-1,UINT64_C(0xaaaaaaaaaaaaaaaa)};
  for(unsigned k=0;k<sizeof(edge)/sizeof(edge[0]);k++){
    x=edge[k];
    same("edge32",x,s32((unsigned)x),count((unsigned)x));
    same("edge64",x,s64(x),count(x));
  }
  same("arbitrary",7,arbitrary(7,-2),1);
  same("unsigned count",7,(int)unsigned_count(7),3);
  same("signed operand",7,signed_x(7),3);
  same("volatile operand",7,volatile_x(7),3);
  same("volatile count",7,volatile_count(7),3);
  same("atomic count",7,atomic_count(7),3);
  same("lossy conversion",0xf0000,unsigned_narrower(0xf0000),1);
  same("extra increment",7,extra(7),4);
  same("early exit",255,early_exit(255),3);
  same("do while",0,bottom(0),1);
  same("external entry",0,entered(0,1),1);
  same("normal entry",7,entered(7,0),3);
  same("escape",7,escaped(7),12);
  same("zero escape",0,escaped(0),9);
  puts("popcount loop: 262156 positive width/input checks; 14 negative runtime checks");
}
