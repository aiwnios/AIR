"""Exercise only a project-owned native fixture, through the same CLI used by scripts/REPL."""
from pathlib import Path
import subprocess, sys, tempfile

exe = sys.argv[1]
checks = 0

def run(opts, expr, output=None, err=None):
    global checks
    p = subprocess.run([exe, *opts, '-e', expr], capture_output=True, text=True, timeout=5)
    if err is not None:
        assert p.returncode > 0 and err in p.stderr, (opts, expr, p.returncode, p.stdout, p.stderr)
    else:
        assert p.returncode == 0 and p.stdout.strip() == output, (opts, expr, p.returncode, p.stdout, p.stderr)
    checks += 1

if len(sys.argv) == 2:
    run([], "'x' ⎕FCALL 42", err='FFI unavailable')
    run(['--ffi','x','/unused','unused','i32(i32)'], '42', err='FFI unavailable')
    run([], '6×7', '42'); print(f'disabled native calls: {checks} checks passed'); sys.exit()

lib = str(Path(sys.argv[2]).resolve())
def binding(alias, sig, sym=None, path=lib):
    return ['--ffi',alias,path,'airpl_test_'+(sym or alias),sig]

bindings = (binding('i32','i32(i32)') + binding('i64','i64(i64)') + binding('f64','f64(f64)') +
            binding('mix','f64(i32,f64,i64)') + binding('step','i32()') + binding('get','i32()') +
            binding('set','void(i32)') + binding('nonfinite','f64()'))
for mode in ([], ['--ref','--no-idioms'], ['--force-jit'], ['--force-jit','--no-idioms']):
    opts = mode+bindings
    for expr, result in [("'i32' ⎕FCALL ¯2147483648",'¯2147483648'), ("'i64' ⎕FCALL 9223372036854775807",'9223372036854775807'),
                        ("'f64' ⎕FCALL 1.25",'1.25'), ("'mix' ⎕FCALL 2 3.5 4",'16'),
                        ("'mix' ⎕FCALL ⌽4 3.5 2",'16'), ("'mix' ⎕FCALL 3↑2 3.5 4 5",'16'),
                        ("'step' ⎕FCALL ⍬",'1'), ("⍴'set' ⎕FCALL 42",'0')]:
        run(opts,expr,result)
    for expr, err in [("'i32' ⎕FCALL 2147483648",'DOMAIN ERROR'),("'i64' ⎕FCALL 1.5",'DOMAIN ERROR'),
                     ("'i64' ⎕FCALL 'a'",'DOMAIN ERROR'),("'i64' ⎕FCALL 2J3",'DOMAIN ERROR'),
                     ("'f64' ⎕FCALL 9007199254740993",'DOMAIN ERROR'), ("'i64' ⎕FCALL 1 2",'LENGTH ERROR'),
                     ("'i64' ⎕FCALL 1 1⍴0",'RANK ERROR'), ("'i64' ⎕FCALL ⊂1 2",'RANK ERROR'),
                     ("'nonfinite' ⎕FCALL ⍬",'DOMAIN ERROR'), ("'absent' ⎕FCALL 0",'no startup FFI'),
                     ("'µ' ⎕FCALL 0",'invalid FFI alias')]:
        run(opts,expr,err=err)
    # The outer reduce and a function alias would ordinarily be eligible for speculative fusion.
    # A nested FFI effect must run once, and apl dyadic argument evaluation stays right-to-left.
    with tempfile.TemporaryDirectory() as td:
        script=Path(td)/'effect.apl'
        script.write_text("'set' ⎕FCALL 10\nV←⍳256\nT←{'step' ⎕FCALL ⍬}\n⎕←+/V+T 0\n⎕←'get' ⎕FCALL ⍬\n⎕←('step' ⎕FCALL ⍬)-'step' ⎕FCALL ⍬\n⎕←'get' ⎕FCALL ⍬\n")
        q=subprocess.run([exe,*opts,str(script)],capture_output=True,text=True,timeout=5)
        assert q.returncode==0 and q.stdout.strip().splitlines()==['35712','11','1','13'],(mode,q.stdout,q.stderr)
        checks+=1

# The F64 ordered-fold kernels can specialize these vector shapes, but must never
# duplicate their nested effectful operand while proving a pattern or falling back.
with tempfile.TemporaryDirectory() as td:
    script = Path(td)/'fold-effects.apl'
    script.write_text("'set' ⎕FCALL 0\nV←384⍴1e100 ¯1e100 1\nT←{'step' ⎕FCALL ⍬}\n"
                      "⎕←+/V×T 0\n⎕←'get' ⎕FCALL ⍬\nP←1e¯200 1e¯200 1e200,253⍴1\n"
                      "⎕←×/P×1+0×T 0\n⎕←'get' ⎕FCALL ⍬\n")
    for mode in (['--ref'],['--force-jit'],['--force-jit','--no-idioms']):
        q=subprocess.run([exe,*bindings,'--dyalog-fold',*mode,str(script)],capture_output=True,text=True,timeout=5)
        assert q.returncode==0 and q.stdout.strip().splitlines()==['1','1','0','2'],(mode,q.stdout,q.stderr)
        checks+=1

# Both operands look like large sums, but their effects still execute once
# in source order. The pair recognizer must not evaluate these operands.
for cfg in (['--ref'], ['--force-jit'], ['--force-jit','--no-idioms']):
    run(cfg+bindings, "V←256⍴0.125 ⋄ ⎕←(+/V+'step' ⎕FCALL ⍬)-+/V+'step' ⎕FCALL ⍬ ⋄ ⎕←'get' ⎕FCALL ⍬", '256\n2')

# A foreign counter makes RHS / column / row order and replay observable.
for cfg in (['--ref'], ['--force-jit'], ['--force-jit','--no-idioms']):
    run(cfg+bindings, "M←3 3⍴0 ⋄ M[('step' ⎕FCALL ⍬);('step' ⎕FCALL ⍬)]←'step' ⎕FCALL ⍬ ⋄ ⎕←M[3;2] ⋄ ⎕←'get' ⎕FCALL ⍬", '1\n3')

run([], "'i32' ⎕FCALL 42",err='no startup FFI')
for sig in ('i32(void)','unknown()','i32(i64,)','i32(i64)x','ptr(i32)','i32('+','.join(['i32']*17)+')'):
    run(binding('i32',sig),'42',err='invalid FFI signature')
run(binding('i32','i32(i32)')*2,'42',err='duplicate FFI alias')
run(binding('i32','i32(i32)',path='lib.so'),'42',err='absolute local')
run(binding('i32','i32(i32)',path='/nonexistent-airpl-ffi-fixture'),'42',err='not a regular file')
run(binding('does_not_exist','i32()'),'42',err='not found')
run(binding('a-b','i32(i32)','i32'),'42',err='ASCII identifiers')
run(['--ffi','i32'],'',err='usage: --ffi')
# The piped REPL continues after errors: a rejected argument must not mutate the fixture.
q = subprocess.run([exe,*bindings], input="'set' ⎕FCALL 42\n'set' ⎕FCALL 1.5\n'get' ⎕FCALL ⍬\n",
                   text=True, capture_output=True, timeout=5)
assert q.returncode == 0 and q.stdout.strip() == '42' and 'DOMAIN ERROR' in q.stderr, (q.stdout,q.stderr)
checks += 1

# Start the real editor with an authorized binding and submit a Unicode expression.
import os, pty, select, time
master, slave = pty.openpty()
child = subprocess.Popen([exe,*bindings], stdin=slave, stdout=slave, stderr=slave)
def until(needle):
    seen = bytearray(); deadline = time.monotonic() + 6
    while needle not in seen:
        left = deadline - time.monotonic()
        assert left > 0 and select.select([master],[],[],left)[0], (needle,bytes(seen[-256:]))
        data = os.read(master,8192); assert data; seen.extend(data)
try:
    until(b'\x1b[?2004h'); os.write(master, "'mix' ⎕FCALL 2 3.5 4\r".encode())
    until(b'\r\n16\r\n'); os.write(master,b'\x04'); assert child.wait(timeout=5) == 0
finally:
    if child.poll() is None: child.kill(); child.wait()
    os.close(master); os.close(slave)
checks += 1
print(f'enabled native calls: {checks} checks passed')
