#!/usr/bin/env python3
"""Check real, balanced RFLAGS snapshots and a user-writable flag bit."""
from pathlib import Path
import re
import subprocess as sp
import sys
import tempfile


SOURCE = r'''
#define READ __builtin_ia32_readeflags_u64
#define WRITE __builtin_ia32_writeeflags_u64
#if !__has_builtin(__builtin_ia32_readeflags_u64) || !__has_builtin(__builtin_ia32_writeeflags_u64)
#error missing flags probes
#endif
_Static_assert(_Generic(READ(),unsigned long long:1,default:0), "RFLAGS result type");
extern __inline __attribute__((gnu_inline,always_inline)) unsigned long long snap(void) {
    return READ();
}
extern __inline __attribute__((gnu_inline,always_inline)) void install(unsigned long long flags) {
    WRITE(flags);
}
int flags_test(void) {
    unsigned long long orig=snap(),a,b;
    unsigned long before,after;
    __asm__ volatile("movq %%rsp,%0" : "=r"(before));
    install(orig | 1);
    a=snap();
    install(orig & ~1ull);
    b=snap();
    install(orig);
    __asm__ volatile("movq %%rsp,%0" : "=r"(after));
    return before==after && (orig&2) && (a&1) && !(b&1);
}
int main(void) { return !flags_test(); }
'''


def main(air,gcc):
    with tempfile.TemporaryDirectory(prefix='air-c23-flags-') as name:
        work=Path(name)
        (work/'flags.c').write_text(SOURCE)
        for cc in (air,gcc):
            for opt in ('-O0','-O2'):
                args=[cc,'-std=gnu11',opt,'-fno-builtin','flags.c']
                sp.run([*args,'-o','flags'],cwd=work,check=True)
                sp.run([work/'flags'],cwd=work,check=True)
                dis=sp.check_output(['objdump','-dr','flags'],cwd=work,text=True)
                body=dis.split('<flags_test>:',1)[1].split('\n\n',1)[0]
                assert len(re.findall(r'\bpushf[q]?\b',body))==3,(cc,opt,body)
                assert len(re.findall(r'\bpopf[q]?\b',body))==3,(cc,opt,body)


if __name__ == '__main__':
    main(*sys.argv[1:])
