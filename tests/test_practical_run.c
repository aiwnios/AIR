#define _GNU_SOURCE
#undef NDEBUG
#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>

static void *load_image(const char *path) {
  FILE *fp=fopen(path,"rb");
  assert(fp);
  void *p=mmap(NULL,4096,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
  assert(p!=MAP_FAILED);
  size_t n=fread(p,1,4096,fp);
  assert(n && n<4096 && !ferror(fp));
  fclose(fp);
  __builtin___clear_cache(p,(char *)p+n);
  assert(mprotect(p,4096,PROT_READ|PROT_EXEC)==0);
  return p;
}

static int win64;
#if defined(__x86_64__)
/* Keep the Win64 indirect calls separate from SysV calls. Inlining both
 * branches lets some host optimizers merge the differently typed calls. */
static __attribute__((noinline)) uint64_t bytes_win(void *p, uintptr_t buf, uint64_t n) {
  uint64_t (__attribute__((ms_abi)) *f)(uintptr_t,uint64_t)=p;
  return f(buf,n);
}

static __attribute__((noinline)) uint64_t clip_win(void *p, uintptr_t buf, uint64_t n,
                                                   float lo, float hi) {
  uint64_t (__attribute__((ms_abi)) *f)(uintptr_t,uint64_t,float,float)=p;
  return f(buf,n,lo,hi);
}
#endif

static uint64_t bytes_call(void *p, const void *buf, uint64_t n) {
#if defined(__x86_64__)
  if (win64) return bytes_win(p,(uintptr_t)buf,n);
#endif
  uint64_t (*f)(uintptr_t,uint64_t)=p;
  return f((uintptr_t)buf,n);
}

static uint64_t clip_call(void *p, const void *buf, uint64_t n, float lo, float hi) {
#if defined(__x86_64__)
  if (win64) return clip_win(p,(uintptr_t)buf,n,lo,hi);
#endif
  uint64_t (*f)(uintptr_t,uint64_t,float,float)=p;
  return f((uintptr_t)buf,n,lo,hi);
}

int main(int argc,char **argv) {
  assert(argc==5);
  win64=!strcmp(argv[1],"x64-win64");
  void *hash=load_image(argv[2]), *ascii=load_image(argv[3]), *clip=load_image(argv[4]);
  assert(bytes_call(hash,NULL,0)==UINT64_C(0xcbf29ce484222325));
  assert(bytes_call(hash,"hello",5)==UINT64_C(0xa430d84680aabd0b));
  assert(bytes_call(ascii,NULL,0)==0);
  assert(clip_call(clip,NULL,0,-0.5f,0.5f)==0);

  unsigned char data[258], expected[258];
  data[0]=0xa1;
  data[257]=0xa2;
  for (unsigned i=0;i<256;i++) data[i+1]=(unsigned char)i;
  memcpy(expected,data,sizeof data);
  uint64_t h=UINT64_C(0xcbf29ce484222325);
  for (unsigned i=0;i<256;i++) {
    h=(h^data[i+1])*UINT64_C(1099511628211);
    assert(bytes_call(hash,data+1,i+1)==h);
    if (i>=97 && i<=122) expected[i+1]=(unsigned char)(i-32);
  }
  assert(bytes_call(ascii,data+1,256)==26);
  assert(memcmp(data,expected,sizeof data)==0);
  assert(bytes_call(ascii,data+1,256)==0);

  float audio[]={99,-INFINITY,-1,-0.5f,-0.0f,0,0.25f,0.5f,2,INFINITY,0,88};
  uint32_t nan=UINT32_C(0x7fc12345);
  memcpy(&audio[10],&nan,sizeof nan);
  float clipped[sizeof audio/sizeof *audio];
  memcpy(clipped,audio,sizeof audio);
  clipped[1]=clipped[2]=-0.5f;
  clipped[8]=clipped[9]=0.5f;
  assert(clip_call(clip,audio+1,10,-0.5f,0.5f)==4);
  assert(memcmp(audio,clipped,sizeof audio)==0);
  assert(clip_call(clip,audio+1,10,-0.5f,0.5f)==0);
  assert(!munmap(hash,4096) && !munmap(ascii,4096) && !munmap(clip,4096));
  puts("AIR_PRACTICAL_PASS");
  return 0;
}
