"""Check exact x64 narrow equality-read widths and compare against a native oracle."""
import os
from pathlib import Path
import re
import subprocess as sp
import sys
import tempfile

CC, GCC = map(os.path.abspath, sys.argv[1:3])
enabled = int(sys.argv[3])
CASES = r'''typedef struct { unsigned char pad[8]; unsigned char tag; } Tag;
typedef struct __attribute__((packed)) { unsigned char pad[7]; unsigned short tag; } Word;
extern int yes(void),no(void),ob(unsigned);
#define BR(test) if(test) return yes(); return no()
int eq8(Tag*p){BR(p->tag==3);}
int ne8(Tag*p){BR(p->tag!=255);}
int zero8(Tag*p){BR(!p->tag);}
int eq16(Word*p){BR(p->tag==0x8001);}
int ne16(Word*p){BR(p->tag!=65535);}
int vol(volatile Tag*p){BR(p->tag==3);}
int atom(unsigned char*p){BR(__atomic_load_n(p,__ATOMIC_ACQUIRE)==3);}
int sg(signed char*p){BR(*p==-2);}
int lt(Tag*p){BR(p->tag<3);}
int extra(Tag*p){unsigned t=p->tag; if(t==3)return ob(t);return ob(t+1);}
int multi(Tag*p){unsigned t=p->tag; ob(t);BR(t==3);}
int side(Tag*p){unsigned t=p->tag; p->tag=9;BR(t==3);}
int skip(Tag*p,int enable){if (!enable) return 7;BR(p->tag==3);}
int big(Tag*p){BR(p->tag==300);}
int hi8(Tag*p){BR(p->tag==128);}
int lo8(Tag*p){BR(p->tag!=127);}
int hi16(Word*p){BR(p->tag==32768);}
int lo16(Word*p){BR(p->tag!=127);}
typedef struct __attribute__((packed)) {char pad[201]; unsigned short tag;} Far;
int far16(Far*p){BR(p->tag==0x1234);}
'''

HARNESS = r'''#define _GNU_SOURCE
#include <sys/mman.h>
#include <unistd.h>
#include <stdlib.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
int yes(void){return 17;} int no(void){return -9;}
int ob(unsigned x){return 1000+(int)x;}
typedef struct { unsigned char pad[8]; unsigned char tag; } Tag;
typedef struct __attribute__((packed)) { unsigned char pad[7]; unsigned short tag; } Word;
typedef struct __attribute__((packed)) { char pad[201]; unsigned short tag; } Far;
extern int eq8(Tag*),ne8(Tag*),hi8(Tag*),lo8(Tag*),zero8(Tag*),eq16(Word*),ne16(Word*);
extern int hi16(Word*),lo16(Word*),far16(Far*),vol(volatile Tag*),atom(unsigned char*);
extern int sg(signed char*),lt(Tag*),extra(Tag*),multi(Tag*),side(Tag*),skip(Tag*,int),big(Tag*);
#define CK(X,V) do {int got=(X),want=(V);++n;if(got!=want){fprintf(stderr,"line %d %d!=%d\n",__LINE__,got,want);abort();}}while(0)
#define BOOL(X) ((X)?17:-9)
int main(void){
  size_t page=(size_t)sysconf(_SC_PAGESIZE);unsigned n=0;
  unsigned char *map=mmap(NULL,page*3,PROT_NONE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
  if(map==MAP_FAILED||mprotect(map+page,page,PROT_READ|PROT_WRITE))return 2;
  for(unsigned loc=0;loc<2;loc++){
    unsigned char *p=loc?map+2*page-9:map+page+16;
    for(unsigned i=0;i<256;i++){
      p[8]=i;Tag *t=(Tag*)p;
      CK(eq8(t),BOOL(i==3)); CK(ne8(t),BOOL(i!=255)); CK(hi8(t),BOOL(i==128));
      CK(lo8(t),BOOL(i!=127));CK(zero8(t),BOOL(i==0));CK(vol(t),BOOL(i==3));
      CK(atom(p+8),BOOL(i==3));CK(sg((signed char*)p+8),BOOL(i==254));CK(lt(t),BOOL(i<3));
      CK(extra(t),1000+(i==3?i:i+1));CK(multi(t),BOOL(i==3));CK(big(t),-9);
      CK(skip(t,1),BOOL(i==3));CK(side(t),BOOL(i==3));CK(p[8],9);
    }
    unsigned char *v=loc?map+2*page-2:map+page+217;
    for(unsigned i=0;i<65536;i++){
      uint16_t x=i;memcpy(v,&x,2);
      CK(eq16((Word*)(v-7)),BOOL(i==0x8001));CK(ne16((Word*)(v-7)),BOOL(i!=65535));
      CK(hi16((Word*)(v-7)),BOOL(i==32768));CK(lo16((Word*)(v-7)),BOOL(i!=127));
      CK(far16((Far*)(v-201)),BOOL(i==0x1234));
    }
  }
  CK(skip((Tag*)map,0),7);CK(skip((Tag*)(map+page*2),0),7);
  printf("%u checks passed\n",n);
  return munmap(map,page*3)!=0;
}
'''

with tempfile.TemporaryDirectory() as tmp:
    os.chdir(tmp)
    Path("cases.c").write_text(CASES)
    Path("harness.c").write_text(HARNESS)
    sp.run([CC, "-O2", "--air-x64-narrow-eq-mem", "-c", "cases.c", "-o", "cases.o"], check=True)
    sp.run([GCC, "-O2", "-no-pie", "harness.c", "cases.o", "-o", "test"], check=True)
    sp.run(["./test"], check=True)
    for symbol in ("eq8", "ne8", "hi8", "lo8", "eq16", "ne16", "hi16", "lo16",
                   "far16", "skip", "vol", "atom", "sg", "lt", "extra", "multi",
                   "side", "big"):
        asm = sp.check_output(["objdump", "-d", "-Mintel", "--disassemble="+symbol,
                               "cases.o"], text=True)
        got = re.findall(r"\bcmp\s+(BYTE|WORD) PTR \[[^\]]+\],0x[0-9a-f]+", asm)
        positive = symbol in ("eq8", "ne8", "hi8", "lo8", "eq16", "ne16",
                              "hi16", "lo16", "far16", "skip")
        expected = ["WORD" if symbol.endswith("16") else "BYTE"] if enabled and positive else []
        assert got == expected, (symbol, got, expected, asm)
