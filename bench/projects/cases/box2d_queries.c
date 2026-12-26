/* Independent deterministic AABB-query workload using the unmodified upstream ManyPyramids scene. */
#define _POSIX_C_SOURCE 200809L
#include <box2d/box2d.h>
#include <stdio.h>
#include <stdint.h>
#include <time.h>
#include <sys/resource.h>
extern b2WorldId ManyPyramids(b2WorldDef*);
static double secs(clockid_t k){struct timespec t; clock_gettime(k,&t); return t.tv_sec+1.0e-9*t.tv_nsec;}
static bool hit(b2ShapeId shape,void *ctx){(void)shape;(*(uint32_t*)ctx)++;return true;}
static uint32_t next(uint32_t *s){*s=(*s*1664525u+1013904223u);return *s;}
int main(void){
 b2WorldDef def=b2DefaultWorldDef();def.workerCount=1;b2WorldId id=ManyPyramids(&def);b2World_Step(id,1.0f/60,4);
 b2QueryFilter filter=b2DefaultQueryFilter();uint32_t s=7;uint64_t total=0,h=UINT64_C(14695981039346656037);unsigned n=65536;
 double t=secs(CLOCK_MONOTONIC),c=secs(CLOCK_PROCESS_CPUTIME_ID);
 for(unsigned i=0;i<n;++i){float x=(float)(next(&s)>>16)*0x1p-8f-128.0f;float y=(float)(next(&s)>>16)*0x1p-8f-16.0f;
  b2AABB aabb={{x,y},{x+3.0f,y+4.0f}};uint32_t count=0;b2World_OverlapAABB(id,aabb,filter,hit,&count);total+=count;h=(h^count)*UINT64_C(1099511628211);}
 c=secs(CLOCK_PROCESS_CPUTIME_ID)-c;t=secs(CLOCK_MONOTONIC)-t;struct rusage ru;getrusage(RUSAGE_SELF,&ru);
 printf("queries %u hits=%llu per_query_count_hash=%016llx\n",n,(unsigned long long)total,(unsigned long long)h);
 fprintf(stderr,"METRIC wall=%.9f cpu=%.9f rss_kib=%ld engine_bytes=%d\n",t,c,ru.ru_maxrss,b2World_GetCounters(id).byteCount);
 b2DestroyWorld(id);return b2GetByteCount()!=0;}
