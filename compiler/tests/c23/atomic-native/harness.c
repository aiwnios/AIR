#define _XOPEN_SOURCE 700
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>

#define COUNT_LOOPS 12000
#define SC_LOOPS 20000

void atomic_reset(void);
void atomic_count(unsigned);
unsigned long atomic_total(void);
unsigned long atomic_readonly(void);
unsigned long atomic_litmus(unsigned);
int atomic_behavior(void);

static pthread_barrier_t bar;
static unsigned long observed[2];
static void wait_barrier(void) {
    int r=pthread_barrier_wait(&bar);
    if(r && r!=PTHREAD_BARRIER_SERIAL_THREAD)abort();
}
static void *worker(void *vp) {
    unsigned id=*(const unsigned *)vp;
    atomic_count(COUNT_LOOPS);
    for(unsigned i=0;i<SC_LOOPS;++i){
        if(!id)atomic_reset();
        wait_barrier();
        observed[id]=atomic_litmus(id);
        wait_barrier();
        if(!id&&!observed[0]&&!observed[1]){
            fprintf(stderr,"SC store-buffering forbidden outcome at iteration %u\n",i);
            abort();
        }
        wait_barrier();
    }
    return NULL;
}
int main(void) {
    unsigned ids[]={0,1};pthread_t t[2];
    int issue=atomic_behavior();
    if(issue){fprintf(stderr,"atomic semantics check %d failed\n",issue);return 1;}
    if(atomic_readonly()!=0x1234567887654321ul)return 2;
    if(pthread_barrier_init(&bar,NULL,2))return 3;
    for(unsigned i=0;i<2;i++)if(pthread_create(&t[i],NULL,worker,&ids[i]))return 4;
    for(unsigned i=0;i<2;i++)if(pthread_join(t[i],NULL))return 5;
    if(atomic_total()!=COUNT_LOOPS*2*3){
        fprintf(stderr,"lost RMW update: %lu\n",atomic_total());return 6;
    }
    printf("%u contended RMWs and %u SC litmus iterations passed\n",
           COUNT_LOOPS*2*4, SC_LOOPS);
    return 0;
}
