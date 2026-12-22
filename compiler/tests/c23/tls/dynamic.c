#define _GNU_SOURCE
#include <dlfcn.h>
#include <pthread.h>
#include <stdint.h>
#include "interface.h"

enum { THREADS=4, CALLS=128 };
typedef void (*Probe)(int, Snapshot *);
typedef struct { int number, failed; uintptr_t address; } Worker;
static pthread_barrier_t entry, leave;
static Probe probe;

static void *worker(void *raw) {
    Worker *w = raw;
    pthread_barrier_wait(&entry);  /* workers predate the dlopened TLS modules */
    if (!probe) return raw;
    int value = 101;
    for (int i=0;i<CALLS;++i) {
        Snapshot s;
        probe(w->number,&s);
        ++value;
        if (s.provider_addr != s.consumer_addr || s.before != value ||
            s.local_state != 10+3*i || s.zero_state != 2+2*i || s.consumer_state != 502+i)
            w->failed = 1;
        value += w->number;
        if (s.after != value || *s.provider_addr != value)
            w->failed = 1;
        uintptr_t address = (uintptr_t)s.provider_addr;
        if (i && address != w->address) w->failed = 1;
        w->address = address;
    }
    pthread_barrier_wait(&leave);  /* all addresses coexist up to this barrier */
    return raw;
}

int main(int argc, char **argv) {
    if (argc != 2) return 1;
    Worker w[THREADS] = {0};
    pthread_t ts[THREADS];
    if (pthread_barrier_init(&entry,0,THREADS+1) || pthread_barrier_init(&leave,0,THREADS+1)) return 2;
    for (int i=0;i<THREADS;++i) {
        w[i].number=i+2;
        if (pthread_create(ts+i,0,worker,w+i)) return 3;
    }
    void *dso=dlopen(argv[1],RTLD_NOW|RTLD_LOCAL);
    if (!dso) return 4;
    /* POSIX dlsym returns the callable symbol through void*. */
    union { void *p; Probe fn; } f = { .p = dlsym(dso,"consumer_run") };
    if (!f.p) return 5;
    probe=f.fn;
    pthread_barrier_wait(&entry);
    pthread_barrier_wait(&leave);
    int failed=0;
    for (int i=0;i<THREADS;++i) {
        if(w[i].failed || !w[i].address) failed=6;
        for(int j=0;j<i;++j) if(w[j].address==w[i].address) failed=7;
    }
    for (int i=0;i<THREADS;++i) pthread_join(ts[i],0);
    dlclose(dso);
    pthread_barrier_destroy(&entry);
    pthread_barrier_destroy(&leave);
    return failed;
}
