#define _POSIX_C_SOURCE 200809L
#include <sqlite3.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <stdint.h>
static double now(void){struct timespec t;clock_gettime(CLOCK_MONOTONIC,&t);return t.tv_sec+1e-9*t.tv_nsec;}
extern unsigned sqlite3Utf8Read(const unsigned char **);
int main(int argc,char **argv){
  sqlite3 *db=0;uint64_t sum=0;double start;int repeat=argc>2?atoi(argv[2]):100;
  if(!strcmp(argv[1],"look")){
    int count=1024,sz=512;char *buf=aligned_alloc(64,count*sz);
    if(!buf||sqlite3_open(":memory:",&db))return 2;
    memset(buf,0,count*sz);
    start=now();
    for(int r=0;r<repeat;r++)if(sqlite3_db_config(db,SQLITE_DBCONFIG_LOOKASIDE,buf,sz,count))return 3;
    double elapsed=now()-start;
    /* Exercise the actual free list, not just a successful return code. */
    sqlite3_stmt *st=0;
    for(int r=0;r<100;r++){
      if(sqlite3_prepare_v2(db,"select hex('lookaside'),abs(-8)",-1,&st,0)||sqlite3_step(st)!=SQLITE_ROW)return 4;
      sum+=sqlite3_column_bytes(st,0)+sqlite3_column_int(st,1);sqlite3_finalize(st);
    }
    sqlite3_close(db);free(buf);printf("%.9f %llu\n",elapsed,(unsigned long long)sum);
  }else{
    enum{C=2048};unsigned char bytes[4*C+1];
    size_t n=0;
    for(int i=0;i<C;i++){
      if(i%8==0){bytes[n++]='A';continue;}
      bytes[n++]=0xf0;bytes[n++]=0x9f;bytes[n++]=0xa6;bytes[n++]=0x80+(i%40);
    }
    bytes[n]=0;start=now();
    for(int r=0;r<repeat;r++){
      const unsigned char *p=bytes;
      while(p<bytes+n)sum+=sqlite3Utf8Read(&p);
      if(p!=bytes+n)return 5;
    }
    printf("%.9f %llu\n",now()-start,(unsigned long long)sum);
  }
  return 0;
}
