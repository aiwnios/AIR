#include <assert.h>
#include <pthread.h>
#include <stddef.h>

int fetch_cases(void), fetch_side(void);
unsigned take_number(void);
enum { threads=4, steps=5000 };
static unsigned rows[threads][steps];

static void *worker(void *data) {
    unsigned *numbers=data;
    for(size_t i=0;i<steps;++i)numbers[i]=take_number();
    return NULL;
}
int main(void) {
    assert(!fetch_cases());
    assert(fetch_side());
    pthread_t workers[threads];
    for(size_t i=0;i<threads;++i)assert(!pthread_create(&workers[i],NULL,worker,rows[i]));
    for(size_t i=0;i<threads;++i)assert(!pthread_join(workers[i],NULL));
    unsigned char seen[threads*steps+1]={0};
    for(size_t i=0;i<threads;++i)
        for(size_t j=0;j<steps;++j){
            unsigned n=rows[i][j];
            assert(n&&n<=threads*steps&&!seen[n]);
            seen[n]=1;
        }
    return 0;
}
