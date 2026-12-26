/* Independent single-worker shell around unchanged upstream Box2D v3.0.0 scenes. */
#define _POSIX_C_SOURCE 200809L
#include <box2d/box2d.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/resource.h>
#include <math.h>
extern b2WorldId LargePyramid(b2WorldDef*), ManyPyramids(b2WorldDef*), JointGrid(b2WorldDef*);
static double secs(clockid_t k){struct timespec t;clock_gettime(k,&t);return (double)t.tv_sec+1.0e-9*t.tv_nsec;}
static uint64_t mix(uint64_t h,uint32_t v){return (h^v)*UINT64_C(1099511628211);}
static uint32_t bits(float a){uint32_t u;memcpy(&u,&a,4);return u;}
int main(int argc,char**argv){
 if(argc!=3)return 2;
 int n=atoi(argv[2]);if(n<1||n>1000)return 2;
 b2WorldDef w=b2DefaultWorldDef();w.enableSleep=false;w.workerCount=1;
 b2WorldId id;
 if(!strcmp(argv[1],"many"))id=ManyPyramids(&w);
 else if(!strcmp(argv[1],"large"))id=LargePyramid(&w);
 else if(!strcmp(argv[1],"joints"))id=JointGrid(&w);else return 2;
 b2World_Step(id,1.0f/60,4); /* create contacts before timed region */
 double t=secs(CLOCK_MONOTONIC),c=secs(CLOCK_PROCESS_CPUTIME_ID);
 for(int i=0;i<n;++i)b2World_Step(id,1.0f/60,4);
 c=secs(CLOCK_PROCESS_CPUTIME_ID)-c;t=secs(CLOCK_MONOTONIC)-t;
 b2Counters z=b2World_GetCounters(id);b2BodyEvents ev=b2World_GetBodyEvents(id);uint64_t h=UINT64_C(14695981039346656037);
 for(int i=0;i<ev.moveCount;i++){b2Transform tr=ev.moveEvents[i].transform;
  if(!isfinite(tr.p.x)||!isfinite(tr.p.y)||!isfinite(tr.q.c)||!isfinite(tr.q.s))return 3;
  h=mix(h,bits(tr.p.x));h=mix(h,bits(tr.p.y));h=mix(h,bits(tr.q.c));h=mix(h,bits(tr.q.s));}
 struct rusage ru;getrusage(RUSAGE_SELF,&ru);
 printf("%s %d bodies=%d shapes=%d contacts=%d joints=%d move=%d state=%016llx\n",argv[1],n,z.bodyCount,z.shapeCount,z.contactCount,z.jointCount,ev.moveCount,(unsigned long long)h);
 fprintf(stderr,"METRIC wall=%.9f cpu=%.9f rss_kib=%ld engine_bytes=%d\n",t,c,ru.ru_maxrss,z.byteCount);
 b2DestroyWorld(id);return b2GetByteCount()!=0;
}
