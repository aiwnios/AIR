#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <math.h>
#include <time.h>
static double ts(void){struct timespec t;clock_gettime(CLOCK_MONOTONIC,&t);return t.tv_sec+t.tv_nsec*1e-9;}
#define START double start=ts()
#define STOP fprintf(stderr,"BENCH %.9f\n",ts()-start)
#define CHECK(x) do { if(!(x)) {fprintf(stderr,"failed at %d: %s\n",__LINE__,#x); exit(2);} } while(0)
static uint64_t sig=0xcbf29ce484222325ULL;
static void digest(const void *p,size_t n) {
 const unsigned char *b=p;
 for(size_t i=0;i<n;++i) sig=(sig^b[i])*1099511628211ULL;
}
static void fill(unsigned char *p,size_t n){
 uint32_t s=1001;
 for(size_t i=0;i<n;++i){s^=s<<13;s^=s>>17;s^=s<<5;p[i]=(i&127)<96?(i/13+i/4096)%97:s>>24;}
}
#if defined(B_LZ4) || defined(B_ZLIB)
#ifdef B_LZ4
#include "lz4.h"
#else
#include "zlib.h"
#endif
int main(int argc,char **argv){
 const int n=16<<20, cap=n+100000; unsigned char *s=malloc(n),*c=malloc(cap),*d=malloc(n);CHECK(s&&c&&d);fill(s,n);
 START; int loops=atoi(argv[1]);size_t k=0;
 for(int i=0;i<loops;++i){
#ifdef B_LZ4
   k=LZ4_compress_default((char*)s,(char*)c,n,cap);CHECK(k>0);
   CHECK(LZ4_decompress_safe((char*)c,(char*)d,k,n)==n);
#else
   unsigned long z=cap,dlen=n; CHECK(compress2(c,&z,s,n,6)==0); k=z;
   CHECK(uncompress(d,&dlen,c,k)==0 && dlen==n);
#endif

 }
 STOP; CHECK(memcmp(d,s,n)==0); digest(c,k); printf("%zu %016llx\n",k,(unsigned long long)sig);
}
#elif defined(B_XXHASH)
#include "xxhash.h"
int main(int argc,char **argv){size_t n=96u<<20;unsigned char *s=malloc(n);CHECK(s);fill(s,n);
 START; uint64_t a=0; for(int i=0;i<atoi(argv[1]);++i) a^=XXH3_64bits_withSeed(s+i%53,n-53,a+i);STOP; printf("%016llx\n",(unsigned long long)a);}
#elif defined(B_QOI)
#include "qoi.h"
int main(int argc,char **argv){int n=1600*1000*4;unsigned char *s=malloc(n);CHECK(s);fill(s,n);
 qoi_desc desc={1600,1000,4,0};int size=0;
 START; for(int i=0;i<atoi(argv[1]);++i){void *enc=qoi_encode(s,&desc,&size);CHECK(enc);qoi_desc got={0};void *out=qoi_decode(enc,size,&got,4);
 CHECK(out&&got.width==desc.width&&got.height==desc.height&&memcmp(s,out,n)==0);
 if(i==0)digest(enc,size);free(out);free(enc);}
 STOP; printf("%d %016llx\n",size,(unsigned long long)sig);}
#elif defined(B_FFT)
#include "kiss_fft.h"
int main(int argc,char **argv){int n=8192; kiss_fft_cfg cfg=kiss_fft_alloc(n,0,0,0); CHECK(cfg);
 kiss_fft_cpx *x=malloc(sizeof(*x)*n),*y=malloc(sizeof(*y)*n);CHECK(x&&y);
 for(int i=0;i<n;++i){x[i].r=((i*31)%997-498)/512.f;x[i].i=((i*97)%109-54)/64.f;}
 START; double sum=0;for(int j=0;j<atoi(argv[1]);++j){x[j%n].r+=0.125f;kiss_fft(cfg,x,y);int k=(j*31)%n;sum+=(double)y[k].r*y[k].r+(double)y[k].i*y[k].i;}
 STOP; printf("%.12g\n",sum);}
#elif defined(B_MP3)
#include "minimp3.h"
int main(int argc,char **argv){FILE *f=fopen(argv[2],"rb");CHECK(f);CHECK(!fseek(f,0,SEEK_END));int n=ftell(f);CHECK(n>0);rewind(f);
 unsigned char *s=malloc(n);CHECK(s&&fread(s,1,n,f)==(size_t)n);fclose(f);int frames=0;short pcm[MINIMP3_MAX_SAMPLES_PER_FRAME];
 START; for(int j=0;j<atoi(argv[1]);++j){mp3dec_t dec;mp3dec_init(&dec);
 for(int i=0;i<n;){mp3dec_frame_info_t fi={0};int k=mp3dec_decode_frame(&dec,s+i,n-i,pcm,&fi);if(!fi.frame_bytes)break;i+=fi.frame_bytes;if(k>0){++frames;if(j==0)digest(pcm,k*fi.channels*sizeof(short));}}}
 STOP; CHECK(frames);printf("%d %016llx\n",frames,(unsigned long long)sig);}
#elif defined(B_JSON)
#include "cJSON.h"
int main(int argc,char **argv){size_t cap=4<<20;char *s=malloc(cap);CHECK(s);int z=0;
 z+=sprintf(s+z,"[");for(int i=0;i<32000;++i)z+=sprintf(s+z,"%s{\"id\":%d,\"name\":\"sample-%d\",\"v\":[1,%d,3],\"ok\":true}",i?",":"",i,i%19,i%31);sprintf(s+z,"]");
 START; long long sum=0;for(int j=0;j<atoi(argv[1]);++j){cJSON *v=cJSON_Parse(s);CHECK(v);cJSON *row; cJSON_ArrayForEach(row,v){cJSON *id=cJSON_GetObjectItemCaseSensitive(row,"id");CHECK(id);sum+=id->valueint;}cJSON_Delete(v);}
 STOP; printf("%lld\n",sum);}
#elif defined(B_SQLITE)
#include "sqlite3.h"
static void sql(sqlite3 *d,const char *q){char *err=0;if(sqlite3_exec(d,q,0,0,&err)!=SQLITE_OK){fprintf(stderr,"%s\n",err?err:sqlite3_errmsg(d));exit(2);}}
int main(int argc,char **argv){sqlite3 *d;CHECK(sqlite3_open(":memory:",&d)==SQLITE_OK);
 sql(d,"create table t(id integer primary key,k integer,v integer,s text); with recursive x(i) as (values(0) union all select i+1 from x where i<199999) insert into t select i,(i*49999)%200000,(i*47)%101,printf('row-%08d',i) from x; create index ix on t(k);");
 sqlite3_stmt *st;const char *q=!strcmp(argv[2],"scan")?"select sum(v+k%11+length(s)) from t where v>20":"select sum(v) from t indexed by ix where k between ?1 and ?1+1023";
 CHECK(sqlite3_prepare_v2(d,q,-1,&st,0)==SQLITE_OK);START; long long sum=0;
 for(int i=0;i<atoi(argv[1]);++i){if(sqlite3_bind_parameter_count(st))CHECK(sqlite3_bind_int(st,1,i*659%198000)==SQLITE_OK);CHECK(sqlite3_step(st)==SQLITE_ROW);sum+=sqlite3_column_int64(st,0);CHECK(sqlite3_reset(st)==SQLITE_OK);}
 STOP; printf("%lld\n",sum);}
#elif defined(B_STB)
#include "stb_image_resize.h"
int main(int argc,char **argv){int w=1920,h=1080,a=930,b=523;unsigned char *s=malloc(w*h*4),*d=malloc(a*b*4);CHECK(s&&d);fill(s,w*h*4);
 START; for(int i=0;i<atoi(argv[1]);++i)CHECK(stbir_resize_uint8(s,w,h,0,d,a,b,0,4));STOP;digest(d,a*b*4);
 printf("%016llx\n",(unsigned long long)sig);}
#endif

