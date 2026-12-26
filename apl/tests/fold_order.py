"""Finite F64 vector reduction order; compare with explicitly ordered binary64."""
import subprocess
import sys
import tempfile

exe = sys.argv[1]
def fold(vals, op, left=True):
    seq = vals if left else vals[::-1]
    result = seq[0]
    for v in seq[1:]:
        result = result + v if op == '+' else result * v
    return result

def apl(vals):
    return " ".join(repr(float(v)).replace("-","¯") for v in vals)

vectors = [
    ('+', [1e100,-1e100,1.]), ('+', [1.,1e100,-1e100]),
    ('+', [1e100,-1e100,1.] * 128),
    ('×', [1e-200,1e-200,1e200]), ('×',[1e200,1e-200,1e-200]),
    ('×', [1e-200,1e-200,1e200] + [1.]*61)]
# Lines shorter than the runner's script-line limit.
for args in (['--ref'],['--force-jit'],['--force-jit','--no-idioms']):
    for flags,left in [([],True),(['--dyalog-fold'],True),(['--strict-fp'],False)]:
        expected=[]
        with tempfile.NamedTemporaryFile(mode='w',suffix='.apl') as f:
            for op,vs in vectors:
                f.write("V←"+apl(vs)+"\n")
                for symbol in ('/','⌿'):
                    f.write(f"⎕←{op}{symbol}V\n")
                    expected.append(fold(vs,op,left))
            f.flush()
            p=subprocess.run([exe,*args,*flags,f.name],text=True,capture_output=True,check=True)
            got=[float(v.replace("¯","-")) for v in p.stdout.splitlines()]
            assert got==expected,(args,flags,got,expected)
# Mode switching in a warm session; scalar forward/backward keys must not collide.
p = subprocess.run([exe,'--force-jit'],input="V←1e100 ¯1e100 1\n]strict-fp\n+/V\n]dyalog-fold\n+/V\n]strict-fp\n+/V\n",
                   capture_output=True,text=True,check=True)
assert [v.strip() for v in p.stdout.splitlines() if v.strip() in ('0','1')]==['0','1','0'],p.stdout
# First-axis form and complex scalars take the same unqualified vector order.
for cfg in ([], ['--ref'], ['--force-jit'], ['--no-idioms']):
    p=subprocess.run([exe,*cfg,'-e','+/1e100J1 ¯1e100J1 1J1'],text=True,capture_output=True,check=True)
    assert p.stdout.strip()=='1J3',(cfg,p.stdout)
    p=subprocess.run([exe,*cfg,'-e','+⌿1e100J1 ¯1e100J1 1J1'],text=True,capture_output=True,check=True)
    assert p.stdout.strip()=='1J3',(cfg,p.stdout)
# Rounded inner product vs an accidentally contracted FMA: (1+b)(1-b)
# rounds to 1 with b=2^-27, but fma(1+b,1-b,-1) yields -2^-54.
for cfg in ([], ['--ref'], ['--force-jit'], ['--force-jit','--no-idioms']):
    n=37
    values=[-1.,1.+2.**-27]+[0.]*(n-2)
    factors=[1.,1.-2.**-27]+[1.]*(n-2)
    code='V←'+apl(values)+'\nW←'+apl(factors)+'\n+/V×W\n'
    p=subprocess.run([exe,*cfg],input=code,text=True,capture_output=True,check=True)
    assert float(p.stdout.strip().splitlines()[-1].replace('¯','-'))==0.,(cfg,p.stdout)
# Renaming a primitive is not composition with a second function.
for cfg in ([], ['--ref'], ['--force-jit']):
    for expression, expected in [('add←+ ⋄ add/1e100 ¯1e100 1', '1'),
                                 ('+∘⊢/1e100 ¯1e100 1', '0')]:
        p=subprocess.run([exe,*cfg,'-e',expression],text=True,capture_output=True,check=True)
        assert p.stdout.strip()==expected,(cfg,expression,p.stdout)
# Index writes detach a shared vector. A SIMD grid certificate from the old
# owner must not bless the new cancellation-sensitive values on a warm cache.
with tempfile.NamedTemporaryFile(mode='w',suffix='.apl') as f:
    f.write('V←0.5+⍳128\nOld←V\n⎕←+/V\nV[⍳128]←128⍴1e100 ¯1e100 1 0\n⎕←+/V\n⎕←+/Old\n'); f.flush()
    for cfg in (['--ref'],['--force-jit'],['--force-jit','--no-idioms']):
        p=subprocess.run([exe,*cfg,f.name],text=True,capture_output=True,check=True)
        assert p.stdout.strip().splitlines()==['8320','1','8320'],(cfg,p.stdout)
print("default/explicit/legacy folding, complex vectors and warm policy switching: PASS")
