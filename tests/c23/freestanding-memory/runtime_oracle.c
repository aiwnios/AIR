/* One TU for both executables: libc controls and freestanding archive. No
 * allocator, clock or I/O here. An unrelated _start prints the same digest. */
typedef unsigned char U;
typedef unsigned long Z;
#ifdef EXPLICIT
#define COPY __builtin_memcpy
#define MOVE __builtin_memmove
#define FILL __builtin_memset
#define COMP __builtin_memcmp
#define LEN __builtin_strlen
#define FIND __builtin_memchr
#define STRCMP __builtin_strcmp
#define STRNCMP __builtin_strncmp
#else
extern void *memcpy(void *,const void *,Z);
extern void *memmove(void *,const void *,Z);
extern void *memset(void *,int,Z);
extern int memcmp(const void *,const void *,Z);
extern Z strlen(const char *);
extern void *memchr(const void *,int,Z);
extern int strcmp(const char*,const char*);
extern int strncmp(const char*,const char*,Z);
#define COPY memcpy
#define MOVE memmove
#define FILL memset
#define COMP memcmp
#define LEN strlen
#define FIND memchr
#define STRCMP strcmp
#define STRNCMP strncmp
#endif
static U buf[16656],snap[16656],ref[16656];
static unsigned long digest=17;
static int touched_d,touched_s,touched_n,touched_byte;
static void *dst(void *p){++touched_d;return p;}
static void *src(void *p){++touched_s;return p;}
static Z count(Z n){++touched_n;return n;}
static int byte(int c){++touched_byte;return c;}
__attribute__((noinline)) static void *cp(void*d,const void*s,Z n){return COPY(dst(d),src((void*)s),count(n));}
__attribute__((noinline)) static void *mv(void*d,const void*s,Z n){return MOVE(dst(d),src((void*)s),count(n));}
__attribute__((noinline)) static void *st(void*d,int v,Z n){return FILL(dst(d),byte(v),count(n));}
__attribute__((noinline)) static int cm(const void*a,const void*b,Z n){return COMP(a,b,n);}
__attribute__((noinline)) static Z ln(const char*a){return LEN(a);}
__attribute__((noinline)) static void *find(const void *p,int c,Z n){return FIND(p,c,n);}
__attribute__((noinline)) static int sc(const char *a,const char*b){return STRCMP(a,b);}
__attribute__((noinline)) static int sn(const char*a,const char*b,Z n){return STRNCMP(a,b,n);}
static void reset(int salt,int range){for(int i=0;i<range;i++)ref[i]=buf[i]=snap[i]=(U)((i*73+salt*13)^(i>>3));}
static int check(int range){
 unsigned long sum=0;
 for(int i=0;i<range;i++){if(buf[i]!=ref[i])return 0;sum+=((unsigned)i+1)*buf[i];}
 digest=digest*131+sum;return 1;
}
int run(unsigned long *out){
 int len[]={0,1,2,3,4,7,8,9,15,16,17,23,31,32,33,63,64,65,95,127,128,129,255,256,257,511,512,513,1023,2048,4095,4096,4097,8192};
 int vals[]={0,1,-1,256,-513,0x40000080};
 for(int k=0;k<(int)(sizeof len/sizeof *len);++k){
  int n=len[k],span=n*2+128;
  for(int off=0;off<8;off++){
   int a=n+40+off,delta[]={0,1,-1,7,-7,15,-15,n-1,1-n};
   for(unsigned j=0;j<sizeof delta/sizeof *delta;j++){
    int b=a+delta[j],range=b+n+1;
    /* Put starts inside the bounded buffer even for the longest
       disjoint copies; the small sizes still exercise a full-word overlap. */
    if(range>16656){b=off+2;range=span;}else if(range<span)range=span;
    reset(n+j,range);for(int i=0;i<n;++i)ref[b+i]=snap[a+i];
    if(mv(buf+b,buf+a,(Z)n)!=buf+b||!check(range))return 1;
   }
   reset(k,span);int d=off+2,s=(3*off+1)%11;
   for(int i=0;i<n;i++)ref[d+i]=snap[s+i];
   if(cp(buf+d,snap+s,(Z)n)!=buf+d||!check(span))return 2;
   for(unsigned v=0;v<sizeof vals/sizeof *vals;v++){
    reset(k+v,span);for(int i=0;i<n;i++)ref[d+i]=(U)vals[v];
    if(st(buf+d,vals[v],(Z)n)!=buf+d||!check(span)||cm(buf,ref,(Z)span))return 3;
   }
   if(n){int pos=d+(n-1)/2;buf[pos]=0x81;ref[pos]=0x7f;
     if(cm(buf+d,ref+d,(Z)n)<=0||cm(ref+d,buf+d,(Z)n)>=0)return 4;}
   for(int i=0;i<n;i++)buf[d+i]=(U)(1+i%254);buf[d+n]=0;
   if(ln((char*)buf+d)!=(Z)n)return 5;
   if(find(buf+d,256,(Z)n)!=0||find(buf+d,256,(Z)n+1)!=buf+d+n)return 7;
   for(int j=0;j<=n;j++)ref[d+j]=buf[d+j];
   if(sc((char*)buf+d,(char*)ref+d)||sn((char*)buf+d,(char*)ref+d,n))return 8;
   if(n){ref[d+n-1]=0;if(sc((char*)buf+d,(char*)ref+d)<=0||
      sn((char*)buf+d,(char*)ref+d,n)<=0||sn((char*)buf+d,(char*)ref+d,n-1))return 9;}
  }
 }
 if(touched_d!=touched_n||touched_s+touched_byte!=touched_n||!touched_n)return 6;
 *out=digest;return 0;
}
