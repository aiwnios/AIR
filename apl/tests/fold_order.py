"""Finite F64 vector reduction order; compare with explicitly ordered binary64."""
import os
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
    for flag,left in [('--dyalog-fold',True),('--strict-fp',False)]:
        expected=[]
        with tempfile.NamedTemporaryFile(mode='w',suffix='.apl') as f:
            for op,vs in vectors:
                f.write("V←"+apl(vs)+"\n")
                for symbol in ('/','⌿'):
                    f.write(f"⎕←{op}{symbol}V\n")
                    expected.append(fold(vs,op,left))
            f.flush()
            p=subprocess.run([exe,*args,flag,f.name],text=True,capture_output=True,check=True)
            got=[float(v.replace("¯","-")) for v in p.stdout.splitlines()]
            assert got==expected,(args,flag,got,expected)
# Mode switching in a warm session; scalar forward/backward keys must not collide.
p = subprocess.run([exe,'--force-jit'],input="V←1e100 ¯1e100 1\n]strict-fp\n+/V\n]dyalog-fold\n+/V\n]strict-fp\n+/V\n",
                   capture_output=True,text=True,check=True)
assert [v.strip() for v in p.stdout.splitlines() if v.strip() in ('0','1')]==['0','1','0'],p.stdout
print("12 vector fold controls per mode and warm policy switching: PASS")
