#define _GNU_SOURCE
#undef NDEBUG
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>

static void *load(const char *path) {
  FILE *f=fopen(path,"rb");
  assert(f);
  void *p=mmap(NULL,4096,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
  assert(p!=MAP_FAILED);
  size_t len=fread(p,1,4096,f);
  assert(!ferror(f) && len && len<4096);
  fclose(f);
  __builtin___clear_cache(p,(char *)p+len);
  assert(mprotect(p,4096,PROT_READ|PROT_EXEC)==0);
  return p;
}

#if defined(__x86_64__)
static __attribute__((ms_abi,noinline)) int compare_win(const void *a,const void *b,size_t n) {
  return memcmp(a,b,n);
}

static __attribute__((noinline)) int64_t call_win_cmp(void *p,const void *a,const void *b,size_t n) {
  int64_t (__attribute__((ms_abi)) *fn)(uintptr_t,const void *,const void *,size_t)=p;
  return fn((uintptr_t)compare_win,a,b,n);
}

static __attribute__((noinline)) void *call_win_copy(void *p,void *a,const void *b) {
  void *(__attribute__((ms_abi)) *fn)(void *,const void *)=p;
  return fn(a,b);
}
#endif

int main(int argc,char **argv) {
  assert(argc==4);
  void *copy=load(argv[1]), *cmp=load(argv[2]);
  unsigned char data[20], src[20];
  for (unsigned i=0;i<20;i++) data[i]=src[i]=(unsigned char)i;
  void *(*copy8)(void *,const void *)=copy;
  int64_t (*compare)(uintptr_t,const void *,const void *,size_t)=cmp;
#if defined(__x86_64__)
  if (!strcmp(argv[3],"x64-win64")) {
    assert(call_win_copy(copy,data+2,data)==data+2);
    assert(call_win_cmp(cmp,data+2,src,8)==0);
    assert(call_win_cmp(cmp,data,src,8)<0);
    assert(call_win_cmp(cmp,src,data,8)>0);
    assert(call_win_cmp(cmp,data,src,0)==0);
  } else
#endif
  {
    assert(copy8(data+2,data)==data+2);
    assert(compare((uintptr_t)memcmp,data+2,src,8)==0);
    assert(compare((uintptr_t)memcmp,data,src,8)<0);
    assert(compare((uintptr_t)memcmp,src,data,8)>0);
    assert(compare((uintptr_t)memcmp,data,src,0)==0);
  }
  assert(munmap(copy,4096)==0 && munmap(cmp,4096)==0);
  return 0;
}
