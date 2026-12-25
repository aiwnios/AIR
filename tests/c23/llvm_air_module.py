#!/usr/bin/env python3
"""Module-only gate for the strict CIR -> AIR LLVM scalar adapter."""
import argparse
import pathlib
import shutil
import subprocess
import tempfile

p = argparse.ArgumentParser()
p.add_argument("aircc")
p.add_argument("--clang", default="clang")
p.add_argument("--opt", default="opt")
p.add_argument("--gcc", default="gcc")
a = p.parse_args()
if not all(shutil.which(x) for x in (a.clang, a.opt, a.gcc)):
    print("SKIP: LLVM verification and GCC oracle required")
    raise SystemExit(77)
cc = str(pathlib.Path(a.aircc).resolve())

def run(cmd):
    return subprocess.run(cmd, check=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE).stdout

source = r'''
extern long ext_object[4];
extern int ext_fn(int);
extern int ext_address_only(int);
static unsigned char local_data[] = {7, 0, '"', '\\', 255};
static long local_zero;
_Alignas(32) unsigned char aligned_data[19] = {1, 2, 3};
const unsigned char *literal = (const unsigned char *)"\001\177\377\"\\";
unsigned char *local_plus = local_data + 3;
long *ext_plus = ext_object + 2;
int (*fun_address)(int) = ext_fn;
int (*address_only)(int) = ext_address_only;
volatile unsigned long observed = 13;
static int internal_fn(int x) { return x * 3 + 1; }
int (*own_address)(int) = internal_fn;
long probe(int x) {
    local_zero += x;
    observed += (unsigned long)x;
    return local_zero + observed + local_plus[-1] + local_plus[1]
         + literal[0] + literal[1] + literal[2] + literal[3] + literal[4]
         + *ext_plus + aligned_data[2] + ext_fn(x)
         + (fun_address == ext_fn) + (own_address == internal_fn)
         + ((((unsigned long)aligned_data) & 31) == 0);
}
'''
driver = r'''
#include <stdio.h>
#include <stdint.h>
#include <assert.h>
long ext_object[4] = {100, 200, 300, 400};
int ext_fn(int x) { return x + 17; }
int ext_address_only(int x) { return x - 19; }
extern long probe(int);
extern unsigned char aligned_data[19];
extern long *ext_plus;
extern int (*fun_address)(int);
extern int (*address_only)(int);
extern unsigned char *other();
extern unsigned char *other_data;
extern const char *other_literal;
extern long *data_only_ext;
int main(void) {
    assert(((uintptr_t)aligned_data & 31) == 0);
    assert(ext_plus == ext_object + 2 && fun_address == ext_fn);
    assert(address_only == ext_address_only && data_only_ext == ext_object + 1);
    assert(other() == other_data && other_data[0] == 99 && other_data[1] == 0);
    assert(other_literal[0] == 121 && other_literal[1] == 0);
    for (int i=0; i<100; ++i) printf("%ld\n", probe(i));
    return 0;
}
'''
negatives = {
    "tls": "_Thread_local int x; int f(void){return x;}",
    "indirect_aggregate_tail": "struct A{int a;}; int f(int (*p)(int,...),int x){struct A a={4};return p(x,a);}",
    "unprototyped": "int f(int (*p)()){return p(2);}",
    "aggregate": "union S{void*p;long i;}; union S f(union S x){return x;}",
    "asm": 'int f(void){__asm__("nop");return 1;}',
    "weak": "__attribute__((weak)) int x; int f(void){return x;}",
    "stack_align": "int f(int *p){_Alignas(32) int x=*p; return x;}",
}
with tempfile.TemporaryDirectory(prefix="air-llvm-module-") as temp:
    d=pathlib.Path(temp)
    src=d/"module.c"; src.write_text(source)
    drv=d/"driver.c"; drv.write_text(driver)
    # Separate translation units intentionally reuse `local_data` and a
    # generated string label; the data-only module must still declare its
    # address-only external relocation target.
    other=d/"other.c"; other.write_text('static unsigned char local_data[] = "c"; unsigned char *other_data=local_data; const char *other_literal="y"; unsigned char *other(void){return local_data;}')
    data=d/"data-only.c"; data.write_text('extern long ext_object[4]; long *data_only_ext=ext_object+1;')
    run([a.gcc,"-O2",str(src),str(other),str(data),str(drv),"-o",str(d/"gcc")])
    oracle=run([str(d/"gcc")])
    for tier in ("-O0","-O2","-O3"):
        ir=d/"module.ll"; obj=d/"module.o"; app=d/"air"
        run([cc,tier,"-std=gnu11","-S","-emit-llvm",str(src),"-o",str(ir)])
        ir_text=ir.read_text()
        assert "; CIR -> AIR -> typed AIR LLVM scalar module" in ir_text
        assert 'align 32' in ir_text and 'getelementptr (i8,' in ir_text
        assert 'internal global' in ir_text and 'load volatile' in ir_text and 'store volatile' in ir_text
        assert 'external global i8' in ir_text and 'declare i32 @"ext_fn"(i32)' in ir_text
        assert 'declare i32 @"ext_address_only"(i32)' in ir_text
        run([a.opt,"-passes=verify","-disable-output",str(ir)])
        run([a.clang,tier,"-c",str(ir),"-o",str(obj)])
        extra=[]
        for extra_src in (other,data):
            extra_ir=d/(extra_src.stem+".ll"); extra_obj=d/(extra_src.stem+".o")
            run([cc,tier,"-std=gnu11","-S","-emit-llvm",str(extra_src),"-o",str(extra_ir)])
            run([a.opt,"-passes=verify","-disable-output",str(extra_ir)])
            run([a.clang,tier,"-c",str(extra_ir),"-o",str(extra_obj)])
            extra.append(str(extra_obj))
        run([a.gcc,"-O2",str(drv),str(obj),*extra,"-o",str(app)])
        assert run([str(app)])==oracle, tier+" global/linkage/relocation result mismatch"
    for name,s in negatives.items():
        bad=d/(name+".c"); bad.write_text(s)
        out=d/(name+".ll")
        r=subprocess.run([cc,"-std=gnu11","-S","-emit-llvm",str(bad),"-o",str(out)],capture_output=True)
        assert r.returncode!=0, name+" unexpectedly supported"
        assert not out.exists() or not out.stat().st_size, name+" left partial LLVM output"
print("AIR LLVM module globals/linkage/relocations: 3 tiers, 3 TUs match GCC; 7 negatives rejected")
