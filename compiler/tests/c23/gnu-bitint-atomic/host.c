#include <pthread.h>
unsigned _BitInt(63) tick(volatile unsigned _BitInt(63)*);
_BitInt(63) set_sign(_BitInt(63)*,unsigned *);
_BitInt(7) toggle(_BitInt(7)*);
static volatile unsigned _BitInt(63) counter;
static void *worker(void *ignored){
    (void)ignored;
    for(unsigned i=0;i<10000;i++)tick(&counter);
    return 0;
}
int main(void){
    pthread_t workers[4];
    unsigned _BitInt(63) max=(unsigned _BitInt(63))-1;
    counter=max;
    if(tick(&counter)!=max||counter!=0)return 1;
    for(unsigned i=0;i<4;i++)if(pthread_create(&workers[i],0,worker,0))return 2;
    for(unsigned i=0;i<4;i++)if(pthread_join(workers[i],0))return 3;
    if(counter!=40000)return 4;
    _BitInt(63) x=3;
    unsigned calls=0;
    if(set_sign(&x,&calls)!=3||calls!=1||x!=-((long long)1<<62)+3)return 5;
    _BitInt(7) y=-7;
    return toggle(&y)!=-7||y!=-2;
}
