"""Small private record transfers: independent contents, bounds and policy."""
from pathlib import Path
import subprocess as sp
import sys
import tempfile

cc, gcc = sys.argv[1:3]
widths = (9, 10, 12, 16)
enable = "--air-private-record-copy"
disable = "--no-air-private-record-copy"

def source(ns, hint="static inline"):
    decl, impl = [], []
    for n in ns:
        decl.append(f"typedef struct {{ unsigned char byte[{n}]; }} R{n};")
        decl.append(f"extern R{n} (*volatile fp{n})(const unsigned char *, unsigned char *, int);")
        impl.append(f"""
{hint} R{n} route{n}(const unsigned char *p, unsigned char *dst, int original) {{
    R{n} a, b, result;
    __builtin_memcpy(&a, p, sizeof a);
    b = a;
    b.byte[0] ^= 0x5a;
    if (original) result = a;
    else result = b;
    __builtin_memcpy(dst, &result, sizeof result);
    return result;
}}
R{n} (*volatile fp{n})(const unsigned char *, unsigned char *, int) = route{n};
""")
    return "\n".join(decl), "\n".join(impl)

decl, impl = source(widths)
checker = r"""
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
static unsigned count;
""" + decl
for n in widths:
    checker += f"""
static void one{n}(unsigned char *p, unsigned char *ref, int src, int dst,
                   int original, size_t len) {{
    unsigned char expected[{n}];
    memcpy(expected, ref+src, {n});
    if (!original) expected[0] ^= 0x5a;
    /* The callee snapshots its source before the destination is touched.
       Overlap here is between byte buffers, never overlapping C assignment. */
    R{n} ret = fp{n}(p+src, p+dst, original);
    memcpy(ref+dst, expected, {n});
    if (memcmp(ret.byte, expected, {n}) || memcmp(ref, p, len)) exit(10);
    ++count;
}}
"""
checker += r"""
int main(void) {
    long page = sysconf(_SC_PAGESIZE);
    if (page < 256) return 2;
    unsigned char *base = mmap(NULL, page*3, PROT_NONE,
                               MAP_PRIVATE|MAP_ANONYMOUS, -1, 0);
    if (base == MAP_FAILED || mprotect(base+page, page, PROT_READ|PROT_WRITE)) return 3;
    unsigned char *p = base+page, *ref = malloc(page);
    if (!ref) return 4;
    for (long i=0;i<page;++i) p[i]=ref[i]=(unsigned char)(i*37+11);
"""
for n in widths:
    checker += f"""
    for(int d=-{n}-1;d<={n}+1;d++) for(unsigned align=0;align<16;align++)
        for(int choice=0;choice<2;choice++){{
            int src=40+(int)align;
            for(int i=0;i<{n};i++) p[src+i]=ref[src+i]=(unsigned char)(i*31+d+align);
            one{n}(p, ref, src, src+d, choice, page);
        }}
    for(int choice=0;choice<2;choice++){{
        one{n}(p,ref,0,page-{n},choice,page);
        one{n}(p,ref,page-{n},0,choice,page);
        one{n}(p,ref,page-{n},page-{n},choice,page);
    }}
"""
checker += '    printf("%u guarded record copies\\n", count); return 0;\n}\n'

def run(*args):
    return sp.check_output(args, cwd=path)

with tempfile.TemporaryDirectory() as work:
    path = Path(work)
    (path/"unit.c").write_text(decl+"\n"+impl)
    (path/"verify.c").write_text(checker)
    run(gcc, "-std=gnu11", "-O2", "-c", "verify.c", "-o", "verify.o")
    run(gcc, "-std=gnu11", "-O2", "unit.c", "verify.o", "-o", "reference")
    gold = run("./reference")
    def obj(opts, src="unit.c"):
        run(cc,*opts,"-c",src,"-o","test.o")
        return (path/"test.o").read_bytes()
    for opts, active in [(["-O3"],True),(["-O3","--no-air-record-select-inline"],True),
            (["-O2"],False),(["-O3","-g"],False),(["-O3","-fno-inline"],False),
            (["-O3","--air-schedule=fast"],False),(["-O3","-mabi=sysv"],False)]:
        blobs=[]
        for flags in ([],[enable],[disable]):
            blobs.append(obj(opts+flags))
            run(gcc,"verify.o","test.o","-o","candidate")
            assert run("./candidate")==gold,opts+flags
        assert blobs[0]==blobs[1] and (blobs[1]!=blobs[2])==active,opts
    # The candidate is not a general expansion of raw memmove or arbitrary copies.
    for ns, hint in [((8,11,13,14,15,17),"static inline"), (widths,"")]:
        d, i = source(ns,hint);(path/"negative.c").write_text(d+"\n"+i)
        assert obj(["-O3",enable],"negative.c")==obj(["-O3",disable],"negative.c"),(ns,hint)
    print(gold.decode().strip()+" per arm; native opt-in/veto, excluded widths and boundary policies passed")
