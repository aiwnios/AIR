#!/usr/bin/env python3
"""Exercise native atomic exchange and loads without fixed pins on ELF TLS."""
from pathlib import Path
import platform
import re
import subprocess as sp
import sys
import tempfile

UNIT = r'''
#include <stdatomic.h>
#include <stdint.h>
static _Thread_local unsigned thread_slot;
static unsigned ready_words[5];
static unsigned char narrow8[4];
static short narrow16[4];
static unsigned narrow32[4];
static uint64_t full64[4];
static void *ptrs[4];
static _Atomic(float) floats[4];
static _Atomic(double) doubles[4];
void enter_tls(unsigned id) { thread_slot=id; }
unsigned get_tls(void) { return thread_slot; }
#define SWAP(name,type,storage) \
  type name(type value) { \
    unsigned slot=thread_slot; \
    return __atomic_exchange_n(&storage[slot],value,__ATOMIC_ACQ_REL); \
  }
SWAP(swap8,unsigned char,narrow8)
SWAP(swap16,short,narrow16)
SWAP(swap32,unsigned,narrow32)
SWAP(swap64,uint64_t,full64)
SWAP(swap_ptr,void *,ptrs)
#define LOAD(name,type,storage) \
  type name(void) { return __atomic_load_n(&storage[thread_slot],__ATOMIC_ACQUIRE); }
LOAD(load8,unsigned char,narrow8)
LOAD(load16,int,narrow16)
LOAD(load32,unsigned,narrow32)
LOAD(load64,uint64_t,full64)
LOAD(load_ptr,void *,ptrs)
LOAD(peek_tls,unsigned,ready_words)
void ignored_load(void) { (void)__atomic_load_n(&ready_words[thread_slot],__ATOMIC_ACQUIRE); }
float load_float(void) { return atomic_load_explicit(&floats[thread_slot],memory_order_acquire); }
double load_double(void) { return atomic_load_explicit(&doubles[thread_slot],memory_order_acquire); }
float swap_float(float value) { return atomic_exchange_explicit(&floats[thread_slot],value,memory_order_acq_rel); }
double swap_double(double value) { return atomic_exchange_explicit(&doubles[thread_slot],value,memory_order_acq_rel); }
unsigned release(unsigned v) {
  return __atomic_exchange_n(&ready_words[thread_slot],v,__ATOMIC_RELEASE);
}
unsigned acquire(unsigned v) {
  return __atomic_exchange_n(&ready_words[thread_slot],v,__ATOMIC_ACQUIRE);
}
unsigned peek_acquire(unsigned slot) { return __atomic_load_n(&ready_words[slot],__ATOMIC_ACQUIRE); }
uint64_t swap_with_live_inputs(uint64_t *a,uint64_t x,uint64_t y,uint64_t z,
                               uint64_t e,uint64_t f,uint64_t g,uint64_t h) {
  unsigned slot=thread_slot;
  uint64_t old=__atomic_exchange_n(a+slot,x,__ATOMIC_RELAXED);
  return old^x^(y+z*2+e*3+f*5+g*7+h*11)^(uintptr_t)a;
}
void store_only(uint64_t val) { __atomic_exchange_n(&full64[thread_slot],val,__ATOMIC_SEQ_CST); }
'''
HOST = r'''
#include <assert.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
extern void enter_tls(unsigned id),store_only(uint64_t val);
extern unsigned get_tls(void),release(unsigned),acquire(unsigned),peek_acquire(unsigned),peek_tls(void);
extern unsigned char load8(void);
extern int load16(void);
extern unsigned load32(void);
extern uint64_t load64(void);
extern void *load_ptr(void);
extern float load_float(void);
extern double load_double(void);
extern void ignored_load(void);
extern unsigned char swap8(unsigned char);
extern short swap16(short);
extern unsigned swap32(unsigned);
extern uint64_t swap64(uint64_t),swap_with_live_inputs(uint64_t*,uint64_t,uint64_t,uint64_t,uint64_t,uint64_t,uint64_t,uint64_t);
extern void *swap_ptr(void*);
extern float swap_float(float);
extern double swap_double(double);
enum { LOOPS=1000 };
static uint64_t plain_payload;
static void *producer(void *ignored) {
  (void)ignored;enter_tls(4);
  for(unsigned i=1;i<=LOOPS;i++) {
    while(peek_tls()!=0) sched_yield();
    plain_payload=UINT64_C(0xbacd000099990011)+i;
    assert(release(1)==0);
  }
  return 0;
}
static void *consumer(void *ignored) {
  (void)ignored;enter_tls(4);
  for(unsigned i=1;i<=LOOPS;i++) {
    while(peek_tls()!=1) sched_yield();
    assert(plain_payload==UINT64_C(0xbacd000099990011)+i);
    assert(acquire(1)==1);
    assert(release(0)==1);
  }
  return 0;
}
static void *widths(void *arg) {
  unsigned id=(unsigned)(uintptr_t)arg;enter_tls(id);
  uint64_t a[4]={14,20,30,40};
  unsigned char v8=0;
  short v16=0;unsigned v32=0;uint64_t v64=0;
  void *q=0;float vf=0;double vd=0;
  for (unsigned j=1;j<=LOOPS;j++) {
    unsigned bits=j+37u*id;
    unsigned char n8=(unsigned char)(bits^0xea);
    short n16=(short)(-30000+17*(int)bits);
    unsigned n32=(0xf00ddbadu+0x100003u*bits);
    uint64_t n64=(UINT64_C(0xead0000043271501)+UINT64_C(0x1010101011)*bits);
    void *nptr=&a[j&3];float nf=(float)bits*0.25f;double nd=-(double)bits*0.125;
    assert(get_tls()==id);
    assert(swap8(n8)==v8);v8=n8;
    assert(swap16(n16)==v16);v16=n16;
    assert(swap32(n32)==v32);v32=n32;
    if(j&1)assert(swap64(n64)==v64);else store_only(n64);
    v64=n64;
    assert(swap_ptr(nptr)==q);q=nptr;
    assert(swap_float(nf)==vf);vf=nf;
    assert(swap_double(nd)==vd);vd=nd;
    assert(load8()==v8 && load16()==v16 && load32()==v32 && load64()==v64);
    assert(load_ptr()==q && load_float()==vf && load_double()==vd);
    ignored_load();
    uint64_t expected=a[id]^n64^(19+20*2+21*3+22*5+23*7+24*11)^(uintptr_t)a;
    assert(swap_with_live_inputs(a,n64,19,20,21,22,23,24)==expected);
    assert(a[id]==n64);
  }
  return 0;
}
int main(void) {
  pthread_t t[6];enter_tls(3);
  for(unsigned i=0;i<4;i++)assert(!pthread_create(t+i,0,widths,(void*)(uintptr_t)i));
  assert(!pthread_create(t+4,0,producer,0));
  assert(!pthread_create(t+5,0,consumer,0));
  for(unsigned i=0;i<6;i++)assert(!pthread_join(t[i],0));
  assert(get_tls()==3 && peek_acquire(4)==0);
  puts("TLS exchange/load widths, live operands and 1000 acquire/release handoffs OK");
}
'''


def main():
    if platform.machine() != 'x86_64' or sys.platform != 'linux':
        return 77
    air = Path(sys.argv[1]).resolve(); gcc = sys.argv[2]
    with tempfile.TemporaryDirectory() as work:
        d=Path(work); c=d/'component.c'; host=d/'host.c'
        c.write_text(UNIT);host.write_text(HOST)
        results=[]
        for cc, flags in [(gcc, ['-O2']), (air, ['-O0']), (air, ['-O2']), (air, ['-O2','--air-schedule=full'])]:
            target=d/'component.o'; exe=d/'test'
            sp.run([cc,'-std=gnu23','-fPIC',*flags,'-c',c,'-o',target],check=True)
            if cc==air:
                x=sp.check_output(['objdump','-dr',target],text=True)
                for name in ('swap8','swap16','swap32','swap64','swap_ptr','swap_float','swap_double','store_only'):
                    body=re.search(fr'<{name}>:\n(.*?)(?:\n\n|\Z)',x,re.S).group(1)
                    assert 'R_X86_64_TLSGD' in body and re.search(r'\bxchg\b[^\n]*\(',body),(flags,name,body)
                for name in ('load8','load16','load32','load64','load_ptr','load_float','load_double','ignored_load'):
                    body=re.search(fr'<{name}>:\n(.*?)(?:\n\n|\Z)',x,re.S).group(1)
                    assert 'R_X86_64_TLSGD' in body and not re.search(r'\block\b|\b(xchg|cmpxchg)\b[^\n]*\(',body),(flags,name,body)
                    # There is a plain load of the TLS index and another of
                    # the addressed scalar, even in ignored_load. Alignment
                    # NOPs may show up as xchg %ax,%ax and are not memory RMWs.
                    loads=re.findall(r'\bmov[zbslwq]*\s+\(%r[a-z0-9]+(?:,[^)]*)?\),%[a-z0-9]+',body)
                    assert len(loads)>=2,(flags,name,body)
            sp.run([gcc,'-O2','-pthread',host,target,'-o',exe],check=True)
            results.append(sp.check_output([exe],timeout=20))
        assert len(set(results))==1,results
        print(results[0].decode().strip())
    return 0


if __name__=='__main__':
    sys.exit(main())
