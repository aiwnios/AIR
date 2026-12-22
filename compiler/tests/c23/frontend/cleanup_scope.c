/* GNU cleanup governs automatic objects and runs on ordinary exits, not on
   longjmp. Linux's guard(mutex) relies on the same construct for unlocking. */
#include <setjmp.h>
#define CLEAN(fn) __attribute__((__cleanup__(fn)))
static int events[32], nb;
static void record(int *v) { events[nb++] = *v; *v = -1; }
static int check(const int *expect, int n) {
    if (nb != n) return 1;
    for (int i=0;i<n;++i) if(events[i]!=expect[i]) return 1;
    nb=0; return 0;
}
static int nested(int early) {
    int a CLEAN(record)=10;
    {
        int b CLEAN(record)=20, c CLEAN(record)=30;
        if(early) return a+b+c;
    }
    return a;
}
static int locked, releases;
typedef int *guard_t;
static guard_t lock(int *p) { if(*p)return (guard_t)0; *p=1; return p; }
static void unlock(guard_t *g) { if(*g){**g=0;++releases;} }
static int map_pin(void) {
    guard_t pin CLEAN(unlock)=lock(&locked);
    if(!pin)return -1;
    return *pin; /* Return value is evaluated before cleanup changes it. */
}
static void loops(void) {
    int i=0;
    for(int guard CLEAN(record)=40; i<4; ++i) {
        int body CLEAN(record)=50+i;
        if(i==0)continue;
        if(i==1)break;
    }
}
static void jump_out(void) {
    int a CLEAN(record)=1;
    {
        int b CLEAN(record)=2;
        goto out;
    }
out:
    events[nb++]=3;
}
static void jump_back(void) {
    int i=0;
again:;
    int a CLEAN(record)=10+i;
    if(++i<2)goto again;
}
static void record_slot(int **slot) { events[nb++]=**slot; }
static void with_vla(int n) {
    int outer CLEAN(record)=7;
    int a[n]; a[n-1]=91;
    int *slot CLEAN(record_slot)=a+n-1;
}
static jmp_buf env;
static void nonlocal_exit(void) {
    int x CLEAN(record)=99;
    longjmp(env,1);
}
int main(void) {
    if(map_pin()!=1||locked||map_pin()!=1||locked||releases!=2)return 1;
    if(nested(1)!=60||check((int[]){30,20,10},3))return 2;
    if(nested(0)!=10||check((int[]){30,20,10},3))return 3;
    loops(); if(check((int[]){50,51,40},3))return 4;
    jump_out(); if(check((int[]){2,3,1},3))return 5;
    jump_back(); if(check((int[]){10,11},2))return 6;
    with_vla(13); if(check((int[]){91,7},2))return 7;
    if(!setjmp(env)) nonlocal_exit();
    return nb!=0;
}
