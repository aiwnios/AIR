#include <pthread.h>
#include <stdio.h>

int check_scalars(void);
void increment_many(unsigned);
unsigned long read_counter(void);

enum { WORKERS = 4, STEPS = 12000 };

static void *run(void *arg) {
    (void)arg;
    increment_many(STEPS);
    return 0;
}

int main(void) {
    int status=check_scalars();
    if (status) { fprintf(stderr,"scalar atomic check %d failed\n",status); return status; }
    pthread_t workers[WORKERS];
    for (int j=0;j<WORKERS;j++) if (pthread_create(&workers[j],0,run,0)) return 70;
    for (int j=0;j<WORKERS;j++) if (pthread_join(workers[j],0)) return 71;
    if (read_counter()!=WORKERS*STEPS) return 72;
    return 0;
}
