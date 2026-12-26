#ifndef MEMORY_LIBS_COMMON_H
#define MEMORY_LIBS_COMMON_H
#define _POSIX_C_SOURCE 200809L
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/resource.h>
static void require(int ok,const char *what) {
    if (!ok) { fprintf(stderr,"invariant failed: %s\n",what); exit(2); }
}
static uint64_t mix(uint64_t state,uint64_t word) {
    return (state ^ word) * UINT64_C(1099511628211);
}
static double seconds(clockid_t clock) {
    struct timespec t; require(clock_gettime(clock,&t)==0,"clock_gettime");
    return (double)t.tv_sec+1e-9*(double)t.tv_nsec;
}
typedef struct { double wall,cpu; } stamp;
static stamp now(void) { stamp t={seconds(CLOCK_MONOTONIC),seconds(CLOCK_PROCESS_CPUTIME_ID)}; return t; }
static void measure(const char *phase,stamp before) {
    stamp after=now();struct rusage r;
    require(getrusage(RUSAGE_SELF,&r)==0,"getrusage");
    fprintf(stderr,"METRIC %s %.9f %.9f %ld\n",phase,after.wall-before.wall,after.cpu-before.cpu,r.ru_maxrss);
}
static unsigned count_arg(int argc,char **argv) {
    require(argc==3,"usage: harness power-of-two-count unique-temp-directory");
    char *end=NULL;unsigned long n=strtoul(argv[1],&end,10);
    require(end && *end=='\0' && n>=512 && n<=1048576 && !(n&(n-1)),"count");
    return (unsigned)n;
}
#endif
