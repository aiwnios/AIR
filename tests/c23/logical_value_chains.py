"""Nested logical values must preserve evaluation count/order, truth and O3 gating."""
import subprocess as sp
import sys
import tempfile
from pathlib import Path

cc, host = sys.argv[1:3]
unit = r"""typedef _Bool Truth;
extern int strcmp(const char *,const char *);
typedef struct {unsigned char kind; const char *text;} Token;
extern Truth digraph(const char*,const char*);
__attribute__((noinline)) Truth token_eq(const Token *t,const char *s){
  const char *text=t->text;if(!text)return 0;
  if(text[0]==s[0])return !text[0]||(text[1]==s[1]&&(!text[1]||!strcmp(text+2,s+2)));
  return t->kind==5 && (s[0]=='['||s[0]==']'||s[0]=='{'||s[0]=='}'||s[0]=='#')&&digraph(text,s);
}
extern volatile unsigned events,order;
__attribute__((noinline)) static int mark(int x,unsigned n){events++;order=order*7+n;return x;}
int mix(int a,int b,int c,int d){return mark(a,1) && (mark(b,2) || (mark(c,3) && mark(d,4)));}
int mix_f(double a,double b,double c,double d){return a && (b || (c && (mark(1,1),d)));}
int mix_p(const int *a,int b,int c){return a && (mark(b,2) || (*a && mark(c,3)));}
int comma(int a,int b,int c){return (mark(a,1),a) || (mark(b,2) && mark(c,3));}
int cond(int a,int b,int c,int d){return a && (b ? mark(c,1) || (mark(d,2)&&mark(a,3)):mark(d,4));}
int mix_complex(double _Complex z, int a, int b) {return a || (z && mark(b,3));}
"""
driver = r"""#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <stdbool.h>
#include <math.h>
volatile unsigned events,order;
typedef struct {unsigned char kind;const char *text;}Token;
bool digraph(const char*a,const char*b){events++;return a[0]==':'&&b[0]==']';}
bool token_eq(const Token*,const char*);int mix(int,int,int,int);int mix_f(double,double,double,double);int mix_p(const int*,int,int);int comma(int,int,int);int cond(int,int,int,int);
int mix_complex(double _Complex,int,int);
int main(void){
 for(int a=-1;a<=1;a++)for(int b=-1;b<=1;b++)for(int k=0;k<4;k++){double _Complex z=k==0?0.0:k==1?1.0i:k==2?NAN:1.0;events=order=0;int x=mix_complex(z,a,b);printf("%d %u %u\n",x,events,order);}
 static const char *const ss[]={"","x","y","xx","xxx",":>","[","]","{","}","#","xyz", "xxz"};
 unsigned h=0;
 for(unsigned c=0;c<8;c++)for(unsigned i=0;i<14;i++)for(unsigned j=0;j<13;j++){Token t={c,i==13?NULL:ss[i]};h=h*33+token_eq(&t,ss[j]);}
 printf("tokens %u %u\n",h,events);
 const double fv[]={-0.0,0.0,-1.0,2.0,NAN,INFINITY,-INFINITY,0x1p-1022};
 for(int a=-2;a<3;a++)for(int b=-2;b<3;b++)for(int c=-2;c<3;c++)for(int d=-2;d<3;d++){
  events=order=0;int m=mix(a,b,c,d);printf("%d %u %u ",m,events,order);
  events=order=0;int p=mix_p(a?&a:NULL,b,c);printf("%d %u %u ",p,events,order);
  events=order=0;int q=comma(a,b,c);printf("%d %u %u ",q,events,order);
  events=order=0;int r=cond(a,b,c,d);printf("%d %u %u\n",r,events,order);
 }
 for(int a=0;a<8;a++)for(int b=0;b<8;b++)for(int c=0;c<8;c++)for(int d=0;d<8;d++){events=order=0;int x=mix_f(fv[a],fv[b],fv[c],fv[d]);printf("%d %u %u\n",x,events,order);}
}
"""

def run(*cmd):
    return sp.check_output(cmd, cwd=work)

with tempfile.TemporaryDirectory() as tmp:
    work = Path(tmp)
    (work / "truth.c").write_text(unit)
    (work / "check.c").write_text(driver)
    run(host, "-O0", "-c", "check.c", "-o", "check.o")
    run(host, "-O0", "truth.c", "check.o", "-o", "ref")
    reference = run("./ref")
    for args, active in ((["-O3"], True), (["-O3", "-g"], True),
                         (["-O3", "--air-schedule=fast"], False),
                         (["-O2"], False), (["-O0"], False)):
        variants = []
        for flags in ([], ["--no-air-logical-value-chains"]):
            run(cc, *args, *flags, "-c", "truth.c", "-o", "truth.o")
            run(host, "check.o", "truth.o", "-o", "run")
            assert run("./run") == reference, (args, flags)
            variants.append((work / "truth.o").read_bytes())
        assert (variants[0] != variants[1]) == active, args

print("logical value chains: effect order, scalar/complex truth and tier/veto parity passed")
