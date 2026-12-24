"""Compare the packed equality against C's promoted scalar equality on native x64."""
import os
import pathlib
import platform
import subprocess as sp
import sys
import tempfile

if platform.machine().lower() not in ("x86_64", "amd64"):
    sys.exit(77)
aircc, cc = map(os.path.abspath, sys.argv[1:3])
with tempfile.TemporaryDirectory() as d:
    d = pathlib.Path(d)
    source = []
    calls = []
    for name, lane in (("u8","unsigned char"), ("s8","signed char"),
                       ("u16","unsigned short"), ("s16","short")):
        for kn, kt in (("si","int"), ("ui","unsigned")):
            for mode, op, rel in (("any","|","=="), ("all","&","!=")):
                fn = f"{name}_{kn}_{mode}"
                init = 0 if mode == "any" else 1
                source.append(f"unsigned {fn}(const {lane} *a, unsigned long n, {kt} k)"
                              f"{{unsigned t={init};for(unsigned long i=0;i<n;++i)"
                              f"t {op}= a[i] {rel} k;return t;}}")
                # Keep the oracle in the harness, not compiled by the compiler under test.
                calls.append(f"""{{ extern unsigned {fn}(const {lane} *,unsigned long,{kt});
                    {lane} a[256]; for(unsigned j=0;j<sizeof(keys)/sizeof(*keys);++j){{
                      {kt} k=({kt})keys[j];
                      for(unsigned i=0;i<256;++i)a[i]=(i%5==0)?-1:1;
                      for(unsigned n=0;n<256;n+=17){{
                        unsigned t={init};for(unsigned i=0;i<n;++i)t {op}= a[i] {rel} k;
                        if({fn}(a,n,k)!=t) return 1;
                      }}
                    }} }}""")
    # The new byte-count recipe must not steal the existing any/all pattern.
    # Check modulo-32 and full-width carries across the vector/tail boundary
    # with the same promoted-key adversaries and a near-overflow initial sum.
    for name, lane in (("u8","unsigned char"), ("s8","signed char")):
        for kn, kt in (("si","int"), ("ui","unsigned")):
            for mode, rt, seed, rel in (
                ("count32", "unsigned", "0xfffffff0u", "=="),
                ("count64", "unsigned long", "0xfffffffffffffff0ul", "!="),
            ):
                fn = f"{name}_{kn}_{mode}"
                source.append(f"{rt} {fn}(const {lane} *a, unsigned long n, {kt} k, {rt} seed)"
                              f"{{{rt} t=seed;for(unsigned long i=0;i<n;++i)"
                              f"t += a[i] {rel} k;return t;}}")
                calls.append(f"""{{ extern {rt} {fn}(const {lane} *,unsigned long,{kt},{rt});
                    {lane} a[256]; for(unsigned j=0;j<sizeof(keys)/sizeof(*keys);++j){{
                      {kt} k=({kt})keys[j];
                      for(unsigned i=0;i<256;++i)a[i]=(i%5==0)?-1:1;
                      for(unsigned n=0;n<256;n+=17){{
                        {rt} t={seed};for(unsigned i=0;i<n;++i)t += a[i] {rel} k;
                        if({fn}(a,n,k,{seed})!=t) return 2;
                      }}
                    }} }}""")
    (d/'kernels.c').write_text('\n'.join(source))
    keys = ('-65537,-32769,-32768,-129,-128,-1,0,1,127,128,255,256,257,32767,'
            '32768,65535,65536,65537,2147483647')
    (d/'main.c').write_text('int main(void){ const int keys[]={'+keys+'};\n' +
                            '\n'.join(calls)+'\nreturn 0;}')
    for tier in ("-O2","-O3"):
        for disabled in (True,False):
            opts = ["--no-air-loop-vectorize"] if disabled else []
            proc = sp.run([aircc,tier,*opts,"-c","kernels.c","-o","kernels.o"],cwd=d,
                          env=dict(os.environ,AIR_CV_TRACE="1"),check=True,
                          stderr=sp.PIPE,text=True)
            traces = proc.stderr.count("AIR_CV_VEC shape=mask")
            if traces != (0 if disabled else len(source)):
                raise SystemExit(f"{tier} disabled={disabled}: {traces} packed mask loops")
            sp.run([cc,"-O0","main.c","kernels.o","-o","check"],cwd=d,check=True)
            sp.run([d/'check'],cwd=d,check=True)
