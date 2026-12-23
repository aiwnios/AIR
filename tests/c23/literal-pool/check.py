"""Preserve module order, earliest eligible symbol, byte equality and alignment."""
from pathlib import Path
import re
import subprocess
import sys
import tempfile

def run(frontend, path, count):
    # Three-byte payload + terminator, with distinct bytes after an interior NUL.
    lines = [
        'static const char first[] asm(".Lc23_string.first") = "a\\0b";',
        'static const char other[] asm(".Lc23_string.second") = "a\\0b";',
        'const void *authored[] = {first,other};',
        'const char *items[] = {',
        *(f'"ordinary-{i}",' for i in range(count)),
        '"a\\0c","a\\0c","a\\0b",0};',
        'const unsigned short *wide=u"x";',
        'const char *narrow="x\\0\\0";',
        'const char *again(void) { return "a\\0b"; }',
    ]
    path.write_text('\n'.join(lines))
    out = subprocess.check_output([frontend,'--emit-cir','-std=gnu11',str(path)],text=True)
    objects = re.findall(r'^object @(\S+) size=(\d+) align=(\d+)',out,re.M)
    generated = [(name,int(size),int(align)) for name,size,align in objects
                 if re.fullmatch(r'\.Lc23_string\.\d+',name)]
    assert len(generated)==count+3, (count,generated)
    # A generated symbol's suffix always denotes its original module ordinal.
    for i,(name,_,_) in enumerate(objects):
        if re.fullmatch(r'\.Lc23_string\.\d+',name):
            assert name == f'.Lc23_string.{i}', (name,i)
    assert sum(size==4 and align==1 for _,size,align in generated)==2
    assert sum(size==4 and align==2 for _,size,align in generated)==1
    assert 'symbol ptr64 @.Lc23_string.first' in out.split('function @again')[1]

with tempfile.TemporaryDirectory() as tmp:
    for count in (3,32,144):
        run(sys.argv[1],Path(tmp)/'literals.c',count)
