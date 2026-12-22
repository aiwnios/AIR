#define _GNU_SOURCE
#include "thin_cache.h"
#include <elf.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <unistd.h>

#define CACHE_MAGIC "AIR-THIN-CACHE\1"
enum { KEY_LIMIT=64*1024*1024, OBJECT_LIMIT=64*1024*1024, ARGS_LIMIT=4096 };
typedef bool (*Consume)(void *ctx,const void *bytes,size_t n);

static uint64_t dec(const unsigned char *p,unsigned n) {
  uint64_t u=0;
  for(unsigned i=0;i<n;++i)u|=(uint64_t)p[i]<<(8*i);
  return u;
}
static void enc(unsigned char *p,uint64_t u) {
  for(unsigned i=0;i<8;++i)p[i]=(unsigned char)(u>>(8*i));
}
static bool chunk(Consume consume,void *ctx,const void *data,size_t len,size_t *left) {
  unsigned char count[8];
  if(len>*left||*left-len<sizeof count||(len&&!data))return false;
  *left-=sizeof count+len;
  enc(count,len);
  return consume(ctx,count,sizeof count)&&(!len||consume(ctx,data,len));
}
static bool walk(const AirThinCacheKey *key,Consume consume,void *ctx) {
  if(!key||!key->backend_identity.len||!key->own_summary.len||!key->imports.len||
     key->argc>ARGS_LIMIT||(key->argc&&!key->argv))return false;
  const AirThinCacheBytes fields[]={key->preprocessed,key->own_summary,key->imports,key->backend_identity};
  size_t left=KEY_LIMIT;
  for(unsigned i=0;i<sizeof fields/sizeof *fields;++i)
    if(!chunk(consume,ctx,fields[i].data,fields[i].len,&left))return false;
  unsigned char nargs[8];enc(nargs,key->argc);
  if(left<sizeof nargs||!consume(ctx,nargs,sizeof nargs))return false;
  left-=sizeof nargs;
  for(size_t i=0;i<key->argc;++i){
    if(!key->argv[i])return false;
    size_t n=strnlen(key->argv[i],left);
    if(!chunk(consume,ctx,key->argv[i],n,&left))return false;
  }
  return true;
}
static const uint64_t init=UINT64_C(14695981039346656037);
static bool hash(void *ctx,const void *data,size_t n) {
  uint64_t h=*(uint64_t *)ctx;
  const unsigned char *p=data;
  for(size_t i=0;i<n;++i)h=(h^p[i])*UINT64_C(1099511628211);
  *(uint64_t *)ctx=h;return true;
}
static bool cache_name(const AirThinCacheKey *key,char name[32]) {
  uint64_t h=init;
  if(!walk(key,hash,&h))return false;
  /* This is only a bucket selector. Even adversarially chosen collisions
   * cannot match a different key: get compares the complete framed key. */
  snprintf(name,32,"air-thin-%016" PRIx64,h);return true;
}
static int open_dir(const char *name) {
  if(!name)return -1;
  int fd=open(name,O_RDONLY|O_DIRECTORY|O_CLOEXEC|O_NOFOLLOW);
  struct stat st;
  if(fd<0)return -1;
  if(fstat(fd,&st)||st.st_uid!=geteuid()||(st.st_mode&077)){
    close(fd);return -1;
  }
  return fd;
}
static int temporary(int dirfd,char name[32]) {
  for(unsigned tries=0;tries<8;++tries){
    uint64_t id;
    if(getrandom(&id,sizeof id,0)!=sizeof id)return -1;
    snprintf(name,32,".air-tmp-%016" PRIx64,id);
    int fd=openat(dirfd,name,O_WRONLY|O_CREAT|O_EXCL|O_CLOEXEC|O_NOFOLLOW,0600);
    if(fd>=0)return fd;
  }
  return -1;
}
static bool write_bytes(void *f,const void *p,size_t n) {
  return fwrite(p,1,n,f)==n;
}
static bool compare_bytes(void *f,const void *p,size_t n) {
  const unsigned char *want=p;
  unsigned char got[16384];
  for(size_t offset=0;offset<n;){
    size_t part=n-offset>sizeof got?sizeof got:n-offset;
    if(fread(got,1,part,f)!=part||memcmp(want+offset,got,part))return false;
    offset+=part;
  }
  return true;
}
static bool range(uint64_t a,uint64_t n,size_t size) {
  return a<=size&&n<=size-a;
}
/* Cache only ordinary Linux/x86-64 relocatable objects. Extended section
 * counts are left to the original compiler path. This is format validation,
 * not trust in arbitrary third-party machine code. */
static bool relocatable(const unsigned char *p,size_t size) {
  enum { HDR=64, SEC=64 };
  if(!p||size<HDR||memcmp(p,ELFMAG,SELFMAG)||
     p[EI_CLASS]!=ELFCLASS64||p[EI_DATA]!=ELFDATA2LSB||p[EI_VERSION]!=EV_CURRENT||
     dec(p+16,2)!=ET_REL||dec(p+18,2)!=EM_X86_64||dec(p+20,4)!=EV_CURRENT||
     dec(p+52,2)!=HDR||dec(p+32,8)||dec(p+56,2)||dec(p+58,2)!=SEC)return false;
  uint64_t shoff=dec(p+40,8),n=dec(p+60,2),str=dec(p+62,2);
  if(shoff<HDR||shoff%8||!n||n>=SHN_LORESERVE||!str||str>=n||!range(shoff,SEC*n,size))return false;
  const unsigned char *sh=p+shoff,*names=sh+str*SEC;
  uint64_t namesoff=dec(names+24,8),nameslen=dec(names+32,8);
  if(dec(sh+4,4)!=SHT_NULL||dec(names+4,4)!=SHT_STRTAB||!nameslen||
     !range(namesoff,nameslen,size)||p[namesoff]||p[namesoff+nameslen-1])return false;
  for(uint64_t i=1;i<n;++i){
    const unsigned char *s=sh+i*SEC;
    uint64_t kind=dec(s+4,4),offset=dec(s+24,8),len=dec(s+32,8);
    uint64_t link=dec(s+40,4),info=dec(s+44,4),align=dec(s+48,8),ent=dec(s+56,8);
    if(dec(s,4)>=nameslen||(align&&(align&(align-1)))||link>=n||
       (kind!=SHT_NOBITS&&!range(offset,len,size)))return false;
    if(kind==SHT_SYMTAB||kind==SHT_DYNSYM){
      if(ent!=24||len%ent||info>len/ent||!link||dec(sh+link*SEC+4,4)!=SHT_STRTAB)return false;
    }
    if(kind==SHT_REL||kind==SHT_RELA){
      if(ent!=(kind==SHT_REL?16u:24u)||len%ent||info>=n||!link||
         (dec(sh+link*SEC+4,4)!=SHT_SYMTAB&&dec(sh+link*SEC+4,4)!=SHT_DYNSYM))return false;
    }
  }
  return true;
}

int air_thin_cache_get(const char *dir,const AirThinCacheKey *key,unsigned char **object,size_t *len) {
  if(!object||!len)return -1;
  *object=NULL;*len=0;
  char name[32];
  if(!cache_name(key,name))return -1;
  int dirfd=open_dir(dir);
  if(dirfd<0)return -1;
  int fd=openat(dirfd,name,O_RDONLY|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK);
  close(dirfd);
  if(fd<0)return 0;
  struct stat st;
  if(fstat(fd,&st)||!S_ISREG(st.st_mode)||st.st_uid!=geteuid()||(st.st_mode&077)||
     st.st_size>KEY_LIMIT+OBJECT_LIMIT+128){close(fd);return 0;}
  FILE *f=fdopen(fd,"rb");
  if(!f){close(fd);return -1;}
  unsigned char meta[16],*buf=NULL;
  int result=0;
  if(!compare_bytes(f,CACHE_MAGIC,sizeof CACHE_MAGIC)||!walk(key,compare_bytes,f)||
     fread(meta,1,sizeof meta,f)!=sizeof meta)goto done;
  uint64_t n=dec(meta,8),want=dec(meta+8,8),h=init;
  long at=ftell(f);
  if(!n||n>OBJECT_LIMIT||at<0||st.st_size-at!=(int64_t)n)goto done;
  buf=malloc((size_t)n);
  if(!buf){result=-1;goto done;}
  if(fread(buf,1,(size_t)n,f)!=(size_t)n||fgetc(f)!=EOF||ferror(f))goto done;
  hash(&h,buf,(size_t)n);
  if(h!=want||!relocatable(buf,(size_t)n))goto done;
  *object=buf;*len=(size_t)n;buf=NULL;result=1;
done:
  free(buf);fclose(f);return result;
}
int air_thin_cache_put(const char *dir,const AirThinCacheKey *key,const void *object,size_t len) {
  char name[32],tmp[32];
  if(len>OBJECT_LIMIT||!relocatable(object,len)||!cache_name(key,name))return -1;
  int dirfd=open_dir(dir);
  if(dirfd<0)return -1;
  int fd=temporary(dirfd,tmp);
  if(fd<0){close(dirfd);return -1;}
  FILE *f=fdopen(fd,"wb");
  bool ok=false;
  if(f){
    unsigned char meta[16];
    uint64_t h=init;hash(&h,object,len);enc(meta,len);enc(meta+8,h);
    ok=write_bytes(f,CACHE_MAGIC,sizeof CACHE_MAGIC)&&walk(key,write_bytes,f)&&
       write_bytes(f,meta,sizeof meta)&&write_bytes(f,object,len);
    if(fclose(f))ok=false;
  }else close(fd);
  /* Readers see either a complete previous record or the new one. There is
   * no fsync durability promise: lost/incomplete records are cache misses. */
  if(ok&&renameat(dirfd,tmp,dirfd,name))ok=false;
  if(!ok)unlinkat(dirfd,tmp,0);
  close(dirfd);
  return ok?0:-1;
}
