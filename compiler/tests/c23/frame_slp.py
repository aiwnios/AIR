"""Public AIRcc path: never infer a plain-memory certificate from an AIR pointer."""
from pathlib import Path
import subprocess as sp
import sys
import tempfile

aircc, hostcc = sys.argv[1:3]
# Bazel passes a runfiles-relative executable; preserve the runfiles path
# while making it independent of the test's per-fixture working directory.
aircc = str(Path(aircc).absolute())
ops = [('&', 'pand'), ('|', 'por'), ('^', 'pxor'), ('+', 'padd'), ('-', 'psub')]
types = [('unsigned char', 1), ('unsigned short', 2), ('unsigned', 4), ('unsigned long long', 8)]
names = []


def emit(name, elem, size, op, case=''):
    n = 16 // size
    field = ('volatile ' if case == 'field' else '') + elem
    members = f'{field} a[{n}]; {elem} b[{n}], d[{n}];'
    body = ['H h=*in;']
    for i in range(n):
        dest, lhs, rhs = f'h.d[{i}]', f'h.a[{i}]', f'h.b[{i}]'
        if case == 'swap' and i == n//2:
            lhs,rhs=rhs,lhs
        if case == 'overlap':
            lhs = f'h.d[{i + 1}]' if i < n-1 else 'h.a[0]'
        if case == 'cast' and i == n//2:
            lhs = f'*(volatile {elem} *)&{lhs}'
        if case == 'atomic' and i == n//2:
            lhs = f'__atomic_load_n(&{lhs},__ATOMIC_RELAXED)'
        if case == 'escape' and i == n//2:
            body.append('observe((void *)&h);')
        body.append(f'{dest}={lhs}{op}{rhs};')
    body.append('*out=h;')
    return ('extern void observe(void*);\n' if case == 'escape' else '') + (
        f'void {name}(void *o,const void *p){{typedef struct {{{members}}} H;'
        'H *out=o;const H *in=p;' + ''.join(body) + '}\n')


def run(args, cwd):
    return sp.run(args, cwd=cwd, check=True, stdout=sp.PIPE, text=True).stdout


def compile_obj(dir, name, flags, level='-O2'):
    run([aircc, *([level] if level else []), *flags, '-c', 'in.c', '-o', name], dir)
    return (dir/name).read_bytes()


with tempfile.TemporaryDirectory() as tmp:
    d = Path(tmp)
    src = []
    for op, asm in ops:
        for elem, size in types:
            insn = asm + ({1:'b',2:'w',4:'d',8:'q'}[size] if op in '+-' else '')
            name = f'k_{insn}{size}'
            src.append(emit(name, elem, size, op))
            names.append((name, op, insn, size))
    (d/'in.c').write_text(''.join(src))
    off = compile_obj(d, 'off.o', ['--no-air-frame-slp'])
    assert off == compile_obj(d, 'last-off.o', ['--air-frame-slp', '--no-air-frame-slp'])
    on = compile_obj(d, 'on.o', ['--air-frame-slp'])
    assert off != on and on == compile_obj(d, 'default.o', [])
    assert on == compile_obj(d, 'last-on.o', ['--no-air-frame-slp', '--air-frame-slp'])
    for tier in [None,'-O0','-Og','-Os','-Oz','-O','-O1','-O2','-O3']:
        a=compile_obj(d,'explicit-off.o',['--no-air-frame-slp'],tier)
        b=compile_obj(d,'explicit-on.o',['--air-frame-slp'],tier)
        default=compile_obj(d,'default.o',[],tier)
        enabled=tier in ['-O','-O1','-O2','-O3']
        assert a != b and default == (b if enabled else a), tier

    for disabled in ['-mno-sse','-mno-sse2','-mgeneral-regs-only','-g']:
        assert compile_obj(d,'guard.o',[disabled]) == compile_obj(d,'guard-off.o',[disabled,'--no-air-frame-slp']), disabled
    for which in ['on','off']:
        dis = run(['objdump','-dr',which+'.o'], d)
        for name, _, asm, _ in names:
            body = dis.split('<'+name+'>:',1)[1].split('\n\n',1)[0].split()
            assert body.count(asm) == (1 if which == 'on' else 0), (name, which, body)
    oracle = '#include <string.h>\n#include <assert.h>\n'
    for elem, size in types:
        n = 16 // size
        oracle += f'typedef struct {{{elem} a[{n}], b[{n}], d[{n}];}} H{size};\n'
    oracle += ''.join(f'void {name}(void*,const void*);\n' for name,_,_,_ in names)
    oracle += 'int main(void){unsigned s=1009; for(unsigned k=0;k<256;k++){'
    oracle += 'unsigned char x[48],r[48];for(unsigned j=0;j<48;j++){s=s*1664525u+1013904223u;x[j]=s>>24;}'
    for name, op, _, size in names:
        oracle += (f'{{H{size} in,out;assert(sizeof(in)==48);memcpy(&in,x,48);memcpy(r,x,48);'
                   f'for(int j=0;j<16;j+={size}){{unsigned long long l=0,q=0;'
                   f'memcpy(&l,x+j,{size});memcpy(&q,x+16+j,{size});'
                   f'l=l{op}q;memcpy(r+32+j,&l,{size});}}'
                   f'{name}(&out,&in);assert(!memcmp(r,&out,48));'
                   f'{name}(&in,&in);assert(!memcmp(r,&in,48));}}')
    (d/'oracle.c').write_text(oracle+'}return 0;}')
    for which in ['on','off']:
        run([hostcc,'-O2','oracle.c',which+'.o','-o','oracle'],d)
        run([str(d/'oracle')],d)
    declines = 0
    for elem, size in [('unsigned', 4), ('unsigned long long', 8)]:
        for op in ['^','+','-']:
            for case in ['field','cast','atomic','escape','overlap'] + (['swap'] if op == '-' else []):
                (d/'in.c').write_text(emit('negative',elem,size,op,case))
                assert compile_obj(d,'baseline.o',['--no-air-frame-slp']) == compile_obj(d,'trial.o',[]), (case,size,op)
                declines += 1
    for elem, size in [('int',4),('long long',8)]:
        for op in ['+','-']:
            (d/'in.c').write_text(emit('signed_decline',elem,size,op))
            assert compile_obj(d,'baseline.o',['--no-air-frame-slp']) == compile_obj(d,'trial.o',[]), (elem,op)
            declines += 1
    (d/'in.c').write_text(''.join(src))
    assert compile_obj(d,'nosse-off.o',['-mno-sse','--no-air-frame-slp']) == compile_obj(d,'nosse-on.o',['-mno-sse','--air-frame-slp'])
    declines += 1
    print(f'AIRcc: 20 scalar-to-native SIMD witnesses, 20480 scalar/packed C results, {declines} byte-identical source declines')
