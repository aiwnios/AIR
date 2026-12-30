#ifdef CJSON_AUDIT_PRELOAD
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdio.h>
#include <errno.h>
#include <stdlib.h>
static unsigned long calls;
double strtod(const char *s,char **end){
 static double (*next)(const char*,char**);
 if(!next){int saved=errno;*(void**)(&next)=dlsym(RTLD_NEXT,"strtod");if(!next)abort();errno=saved;}
 ++calls;return next(s,end);
}
__attribute__((destructor)) static void counted(void){fprintf(stderr,"AUDIT_LIBC_STRTOD %lu\n",calls);}
#else
/* Independent host-side strtod oracle. The shim is a separately produced object.
 * Its fallback is redirected to audit_real(), which counts and calls libc;
 * libc's result is also called separately for the independent reference. */
#pragma STDC FENV_ACCESS ON
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <locale.h>
#include <fenv.h>
#include <errno.h>
#include <inttypes.h>
#ifndef AUDIT_ENTRY
#error pass the name of the separately compiled conversion function
#endif
extern double AUDIT_ENTRY(const char *,char **);
static unsigned fallback, cases;
double audit_real(const char *s,char **e){++fallback;return strtod(s,e);}
typedef double (*converter)(const char *,char **);
struct obs {uint64_t value;long end;int err,flags,round;};
static struct obs observe(converter fn,const char *s,int want_end,int state){
 char *e=(char*)s; struct obs o; feclearexcept(FE_ALL_EXCEPT);
 if(state)feraiseexcept(FE_DIVBYZERO|FE_INVALID);
 errno=state?EDOM:0;double d=fn(s,want_end?&e:NULL);
 o.err=errno;o.flags=fetestexcept(FE_ALL_EXCEPT);o.round=fegetround();
 memcpy(&o.value,&d,sizeof o.value);o.end=want_end?e-s:-1;return o;
}
static void check(const char *s,int expectfast,int mode,int state,int end){
 if(fesetround(mode))exit(3);
 struct obs a=observe(strtod,s,end,state);fallback=0;
 struct obs b=observe(AUDIT_ENTRY,s,end,state);
 if(a.value!=b.value||a.end!=b.end||a.err!=b.err||a.flags!=b.flags||a.round!=b.round||
     (expectfast>=0&&fallback!=(unsigned)!expectfast)){
   fprintf(stderr,"FAIL %.80s [len %zu] %s r=%d seed=%d end=%d calls=%u want=%d, "
    "lib=%016" PRIx64 "/%ld/%d/%x/%x new=%016" PRIx64 "/%ld/%d/%x/%x\n",
    s,strlen(s),setlocale(LC_NUMERIC,NULL),mode,state,end,fallback,expectfast,
    a.value,a.end,a.err,a.flags,a.round,b.value,b.end,b.err,b.flags,b.round);exit(1);
 }
 ++cases;
}
static uint64_t rng=UINT64_C(0x91abe39681566910);
static uint64_t next(void){rng^=rng<<13;rng^=rng>>7;return rng^=rng<<17;}
int main(int argc,char **argv){
 if(argc!=2||!setlocale(LC_ALL,argv[1]))return 77;
 static const int modes[]={FE_TONEAREST,FE_UPWARD,FE_DOWNWARD,FE_TOWARDZERO};
 static const char *const fast[]={"0","-0","+0","-000","+0000123","007","9","19","31","32000",
    "0000000000000000000000000000000000000000000000000000000000000001",
    "9007199254740990","9007199254740991","9007199254740992","-9007199254740992",
    "+9007199254740992","0009007199254740992"};
 static const char *const slow[]={"","+","-"," ","\t12","12 ","12X","12\n","1e","1e-","1.0",
    ".","-,5",",5","0,5","1.25","-0.0","-0,0","0e0","1e+300","1e9999","-1e-9999",
    "0x1.2p3","-0X1P-1074","nan","nan(0x123)","-NaN","Inf","-infinity","++12","1-2",
    "9007199254740993","-9007199254740993","0009007199254740993",
    "18446744073709551616","99999999999999999999999999","1\xc2\xa0""234","\xd9\xa1\xd9\xa2\xd9\xa3"};
 char buf[4096];for(unsigned m=0;m<4;m++){
  for(int state=0;state<2;state++)for(int end=0;end<2;end++){
   for(unsigned j=0;j<sizeof fast/sizeof *fast;j++)check(fast[j],1,modes[m],state,end);
   for(unsigned j=0;j<sizeof slow/sizeof *slow;j++)check(slow[j],0,modes[m],state,end);
   for(int delta=-20;delta<=20;delta++)for(int neg=0;neg<2;neg++){
     snprintf(buf,sizeof buf,"%s%" PRIu64,neg?"-":"",UINT64_C(9007199254740992)+delta);
     check(buf,delta<=0,modes[m],state,end);
   }
  }
  memset(buf,'0',sizeof buf);buf[sizeof buf-2]='7';buf[sizeof buf-1]=0;check(buf,1,modes[m],1,1);
  memset(buf,'9',sizeof buf-1);check(buf,0,modes[m],1,1);
  for(unsigned i=0;i<4096;i++){
   uint64_t v=next()%UINT64_C(9007199254740993);
   snprintf(buf,sizeof buf,"%s%0*" PRIu64,i%3==1?"-":i%3==2?"+":"",1+(int)(i%24),v);
   check(buf,1,modes[m],i&1,(i>>1)&1);
  }
 }
 /* Every numeric lexeme present in the actual 32k-row JSON, not a sample. */
 for(unsigned id=0;id<32000;id++){
  snprintf(buf,sizeof buf,"%u",id);check(buf,1,FE_TONEAREST,0,1);
 }
 printf("PASS %s %u numeric value/sign/offset/errno/fenv/dispatch checks\n",argv[1],cases);
 return 0;
}
#endif
