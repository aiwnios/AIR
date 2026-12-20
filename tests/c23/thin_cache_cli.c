/* Private fixture: expose the write/read API without changing aircc. */
#include "../../tools/c23/thin_cache.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static AirThinCacheBytes read_bytes(const char *path) {
  FILE *f=fopen(path,"rb");
  if(!f||fseek(f,0,SEEK_END))exit(2);
  long len=ftell(f);
  if(len<0||fseek(f,0,SEEK_SET))exit(2);
  void *p=malloc((size_t)len+1);
  if(!p||fread(p,1,(size_t)len,f)!=(size_t)len||fclose(f))exit(2);
  return (AirThinCacheBytes){p,(size_t)len};
}
int main(int argc,char **argv) {
  if(argc<8)return 2;
  AirThinCacheKey key={.preprocessed=read_bytes(argv[3]),.own_summary=read_bytes(argv[4]),
    .imports=read_bytes(argv[5]),.backend_identity=read_bytes(argv[6]),
    .argc=(size_t)argc-8,.argv=(const char *const *)(argv+8)};
  int r;
  if(!strcmp(argv[1],"put")){
    AirThinCacheBytes obj=read_bytes(argv[7]);
    r=air_thin_cache_put(argv[2],&key,obj.data,obj.len);
    free((void *)obj.data);
  }else if(!strcmp(argv[1],"get")){
    unsigned char *obj=NULL;size_t size=0;
    r=air_thin_cache_get(argv[2],&key,&obj,&size);
    if(r==1){
      FILE *f=fopen(argv[7],"wb");
      if(!f||fwrite(obj,1,size,f)!=size||fclose(f))r=-1;
    }
    free(obj);
  }else r=-1;
  free((void *)key.preprocessed.data);free((void *)key.own_summary.data);
  free((void *)key.imports.data);free((void *)key.backend_identity.data);
  printf("%d\n",r);
  return 0;
}
