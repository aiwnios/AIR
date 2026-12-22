#!/usr/bin/env python3
"""Check real counter instructions; never execute RDPMC without a PMU setup."""
from pathlib import Path
import re
import subprocess as sp
import sys
import tempfile


SOURCE = r'''
#if !__has_builtin(__builtin_ia32_rdtsc)
#error missing RDTSC probe
#endif
#if !__has_builtin(__builtin_ia32_rdtscp) || !__has_builtin(__builtin_ia32_rdpmc)
#error missing counter builtin probe
#endif
extern __inline __attribute__((gnu_inline,always_inline)) unsigned long long clock_inline(void) {
    return __builtin_ia32_rdtsc();
}
unsigned long long clock_read(void) { return clock_inline(); }
unsigned long long clock_aux(unsigned *out) { return __builtin_ia32_rdtscp(out++); }
unsigned long long pmu_read(int selector) { return __builtin_ia32_rdpmc(selector); }
void pmu_discard(int selector) { (void)__builtin_ia32_rdpmc(selector); }
'''

HARNESS = r'''
#include <cpuid.h>
#include <sys/prctl.h>
extern unsigned long long clock_read(void),clock_aux(unsigned *);
int main(void) {
    unsigned a,b,c,d;
    int tsc_control=0;
    if (prctl(PR_GET_TSC,&tsc_control,0,0,0) || tsc_control != PR_TSC_ENABLE) return 0;
    if (!__get_cpuid(1,&a,&b,&c,&d) || !(d & (1u<<4))) return 0;
    if (!clock_read()) return 1;
    if (__get_cpuid(0x80000001u,&a,&b,&c,&d) && (d & (1u<<27))) {
        unsigned aux[2]={~0u,~0u};
        if (!clock_aux(aux) || aux[0]==~0u || aux[1]!=~0u) return 2;
    }
    return 0;
}
'''


def main(air, gcc):
    with tempfile.TemporaryDirectory(prefix='air-c23-counter-') as name:
        work = Path(name)
        (work / 'counter.c').write_text(SOURCE)
        (work / 'harness.c').write_text(HARNESS)
        sp.run([gcc,'-O2','-c','harness.c','-o','harness.o'],cwd=work,check=True)
        for cc in (air,gcc):
            for opt in ('-O0','-O2'):
                sp.run([cc,'-std=gnu11',opt,'-fno-builtin','-c','counter.c','-o','counter.o'],cwd=work,check=True)
                dis = sp.check_output(['objdump','-dr','counter.o'],cwd=work,text=True)
                for name,op in [('clock_read','rdtsc'),('clock_aux','rdtscp'),('pmu_read','rdpmc'),('pmu_discard','rdpmc')]:
                    body = dis.split(f'<{name}>:',1)[1].split('\n\n',1)[0]
                    assert re.search(r'\b'+op+r'\b',body), (cc,opt,body)
                sp.run([gcc,'harness.o','counter.o','-o','counter'],cwd=work,check=True)
                sp.run([work/'counter'],cwd=work,check=True)


if __name__ == '__main__':
    main(*sys.argv[1:])
