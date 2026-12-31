#!/usr/bin/env python3
"""GCC-compatible TU visibility defaults, without local-binding extern imports."""
import os
import platform
import re
import shutil
import subprocess as sp
import sys
from pathlib import Path
from tempfile import TemporaryDirectory

if platform.system() != 'Linux' or platform.machine() not in ('x86_64', 'amd64') or not shutil.which('readelf'):
    sys.exit(77)
cc = str(Path(sys.argv[1]).resolve())
gcc = sys.argv[2] if len(sys.argv) > 2 and sys.argv[2] else shutil.which('gcc')
if not gcc:
    sys.exit(77)


def run(*args, env=None):
    p = sp.run(list(map(str, args)), text=True, capture_output=True, env=env)
    assert p.returncode == 0, (args, p.returncode, p.stdout, p.stderr)
    return p.stdout


def syms(obj, dynamic=False):
    out = run('readelf', '-W', '--dyn-syms' if dynamic else '--syms', obj)
    rows = {}
    for line in out.splitlines():
        x = line.split()
        if len(x) >= 8 and x[0].endswith(':') and x[0][:-1].isdigit():
            rows[x[7]] = (x[4], x[5], x[6] == 'UND')
    return rows


with TemporaryDirectory(prefix='air-vis-default-') as tmp:
    d = Path(tmp)
    # Cross multiple index growth boundaries. Names sharing initial hash slots
    # must keep their independent ELF choices in both the driver and assembler.
    bulk = d/'many.c'
    modes = ('default', 'hidden', 'protected', 'internal')
    names = [f'vis_symbol_{i}' for i in range(129)]
    bulk.write_text(''.join(f'int {n} __attribute__((visibility("{modes[i%4]}"))) = {i};\n'
                            for i, n in enumerate(names)))
    objs = [d/'many-gcc.o', d/'many-air.o']
    for compiler, obj in zip((gcc, cc), objs):
        run(compiler, '-fPIC', '-O2', '-c', bulk, '-o', obj)
    ga, aa = map(syms, objs)
    for i, name in enumerate(names):
        assert aa[name] == ga[name] == ('GLOBAL', modes[i%4].upper(), False)
    src = d/'provider.c'
    src.write_text(r'''
#define PUB __attribute__((visibility("default")))
#define HID __attribute__((visibility("hidden")))
extern long redeclared;
long redeclared;
long private_data = 7;
_Static_assert(!__builtin_has_attribute(private_data,visibility("hidden")), "flag is not a declaration attribute");
static long local_data __attribute__((used));
static inline __attribute__((used)) long local_inline(void) { return 11; }
__thread long tls_implicit = 13;
HID __thread long tls_explicit = 17;
PUB __thread long tls_public = 19;
extern PUB long public_data;
long public_data = 23;
long leaf(void); long leaf(void) { return private_data; }
extern long alias_leaf(void) __attribute__((alias("leaf")));
extern long weak_alias(void) __attribute__((weak,alias("leaf")));
__attribute__((weak)) long weak_defined = 3;
extern __attribute__((weak)) long weak_import;
extern long import_data;
extern long import_fn(long);
inline long inline_only(long x) { return x + 1; }
extern PUB long probe(void);
long probe(void) {
    return redeclared + private_data + leaf() + alias_leaf() + weak_alias() + public_data +
           weak_defined + (&weak_import ? weak_import : 0) + local_data +
           import_fn(import_data) + tls_implicit + tls_explicit + tls_public + inline_only(2);
}
''')
    ref = d/'ref.c'
    ref.write_text(r'''
#define PUB __attribute__((visibility("default")))
#define HID __attribute__((visibility("hidden")))
extern __thread long tls_implicit;
extern HID __thread long tls_explicit;
extern PUB __thread long tls_public;
extern long private_data;
extern PUB long public_data;
PUB long import_data = 29;
PUB long import_fn(long x) { return x + 1; }
PUB long inline_only(long x) { return x + 1; }
PUB long cross(void) { ++tls_implicit; ++tls_explicit; ++tls_public; return tls_implicit + tls_explicit + tls_public + private_data + public_data; }
''')
    driver = d/'main.c'
    driver.write_text(r'''
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
extern long probe(void),cross(void);
static void *worker(void *raw) {
    long override = (long)(uintptr_t)raw;
    long base = override ? 105 : 23;
    if(probe()!=7+7+7+7+base+3+30+13+17+19+3) return (void *)1;
    if(cross()!=14+18+20+7+base) return (void *)2;
    if(cross()!=15+19+21+7+base) return (void *)3;
    return 0;
}
int main(int argc,char **argv) {
    (void)argv; pthread_t t[4]; void *r;
    for(int i=0;i<4;i++) if(pthread_create(t+i,0,worker,(void*)(uintptr_t)(argc>1))) return 10;
    for(int i=0;i<4;i++) if(pthread_join(t[i],&r)||r) return 20;
    return 0;
}
''')
    override = d/'override.c'
    override.write_text('long public_data=105; long private_data=400; long leaf(void){return 400;} long weak_defined=400; long weak_alias(void){return 400;}\n')
    preload = d/'override.so'
    run(gcc, '-shared', '-fPIC', override, '-o', preload)
    expected_names = ('redeclared', 'private_data', 'local_data', 'local_inline', 'tls_implicit', 'tls_explicit',
                      'tls_public', 'public_data', 'leaf', 'alias_leaf', 'weak_alias', 'weak_defined', 'weak_import',
                      'import_data', 'import_fn', 'inline_only', 'probe')
    # O0 keeps inline-only and every external reference visible to the oracle.
    for mode in ('default', 'hidden', 'internal', 'protected'):
        gobj = d/'gcc.o'
        run(gcc, '-std=gnu11', '-O0', '-fPIC', '-fvisibility='+mode, '-c', src, '-o', gobj)
        reference = syms(gobj)
        for assembler in ('-fintegrated-as', '-fno-integrated-as'):
            obj = d/'air.o'
            run(cc, '-std=gnu11', '-O0', '-fPIC', assembler, '-fvisibility='+mode, '-c', src, '-o', obj)
            actual = syms(obj)
            for name in expected_names:
                assert actual.get(name) == reference.get(name), (mode, assembler, name, actual.get(name), reference.get(name))
    # Last switch wins; explicit hidden remains hidden, default unchanged.
    obj = d/'air-reset.o'
    plain = d/'air-plain.o'
    run(cc, '-O0', '-fPIC', '-std=gnu11', '-fvisibility=hidden', '-fvisibility=default', '-c', src, '-o', obj)
    run(cc, '-O0', '-fPIC', '-std=gnu11', '-c', src, '-o', plain)
    assert obj.read_bytes() == plain.read_bytes()
    bad = sp.run([cc, '-fvisibility=bogus', '-c', str(src), '-o', str(obj)], text=True, capture_output=True)
    assert bad.returncode and 'visibility' in bad.stderr
    bad = sp.run([cc, '--target=wasm32-wasi', '-ffreestanding', '-fvisibility=hidden', '-S', str(src), '-o', str(obj)], text=True, capture_output=True)
    assert bad.returncode and 'visibility' in bad.stderr, bad.stderr
    for opt in ('-O0', '-O2', '-O3'):
        for assembler in ('-fintegrated-as', '-fno-integrated-as'):
            p, r = d/'prov.o', d/'ref.o'
            # Both AIR objects must link correctly as a DSO and as a PIE.
            for pic in ('-fPIC', '-fPIE'):
                run(cc, '-std=gnu11', opt, pic, assembler, '-fvisibility=hidden', '-c', src, '-o', p)
                run(cc, '-std=gnu11', opt, pic, assembler, '-fvisibility=hidden', '-c', ref, '-o', r)
                actual = syms(r)
                for name, vis in (('tls_implicit','DEFAULT'), ('tls_explicit','HIDDEN'), ('tls_public','DEFAULT'), ('private_data','DEFAULT')):
                    assert actual[name][1] == vis and actual[name][2], (name, actual[name])
                rel = run('readelf', '-Wr', r)
                if pic == '-fPIC' or opt == '-O0':
                    for name in ('tls_implicit','tls_explicit','tls_public'):
                        assert any('R_X86_64_TLSGD' in l and name in l for l in rel.splitlines()), rel
                else:
                    for name, model in (('tls_implicit','R_X86_64_GOTTPOFF'), ('tls_explicit','R_X86_64_TPOFF32'), ('tls_public','R_X86_64_GOTTPOFF')):
                        assert any(model in l and name in l for l in rel.splitlines()), (name, rel)
                exe = d/'main'
                if pic == '-fPIC':
                    lib = d/'lib.so'
                    run(gcc, '-shared', '-Wl,--no-undefined', p, r, '-o', lib)
                    exported = syms(lib, True)
                    assert all(n in exported for n in ('probe','cross','public_data','tls_public','import_fn')), exported
                    assert all(n not in exported for n in ('private_data','leaf','alias_leaf','weak_alias','tls_implicit','tls_explicit','weak_defined')), exported
                    run(gcc, '-pthread', driver, lib, '-o', exe)
                    run(exe)
                    run(exe, 'override', env=dict(os.environ, LD_PRELOAD=str(preload)))
                else:
                    run(gcc, '-pthread', '-fPIE', '-pie', driver, p, r, '-o', exe)
                    run(exe)
                    # No dynamic TLS relocation remains for executable-defined TLS.
                    rel = run('readelf', '-Wr', exe)
                    assert not re.search(r'R_X86_64_(TLSGD|TPOFF64|GOTTPOFF).*tls_(implicit|explicit|public)', rel), rel
            print(opt, assembler, 'PIC/PIE, 4 TLS threads, exports/interposition passed')
    # Swap the compiler used for provider and consumer independently to verify
    # the visibility and TLS ABI of mixed native/GCC ELF objects.
    for compilers in ((gcc,cc),(cc,gcc)):
        p,r=d/'mixed-prov.o',d/'mixed-ref.o'
        for compiler,source,out in ((compilers[0],src,p),(compilers[1],ref,r)):
            run(compiler,'-std=gnu11','-O2','-fPIC','-fvisibility=hidden','-c',source,'-o',out)
        lib,exe=d/'mixed.so',d/'mixed'
        run(gcc,'-shared','-Wl,--no-undefined',p,r,'-o',lib)
        run(gcc,'-pthread',driver,lib,'-o',exe)
        run(exe)
        run(exe,'override',env=dict(os.environ,LD_PRELOAD=str(preload)))
        print('mixed compiler PIC/TLS interposition passed',compilers)
