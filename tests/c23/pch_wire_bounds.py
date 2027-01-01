#!/usr/bin/env python3
"""Invalid-size, string, template and stream fields with valid framing checksum."""
from pathlib import Path
import os, struct, subprocess as sp, sys, tempfile
if not sys.platform.startswith("linux"):raise SystemExit(77)
cc=str(Path(sys.argv[1]).resolve());mask=0xffffffff;prime=16777619
def u(buf,i):return struct.unpack_from('<I',buf,i)[0]
def checksum(v):
    a,b,c,d=2166136261,1,3,5
    i=0
    while i+16<=len(v):
        w,x,y,z=struct.unpack_from('<4I',v,i);i+=16
        a,b,c,d=[((l^r)*prime)&mask for l,r in zip((a,b,c,d),(w,x,y,z))]
    for m in (b,c,d):a=((a*prime)&mask)^m
    a=(a*prime)&mask
    for m in v[i:]:a=((a^m)*prime)&mask
    return a
with tempfile.TemporaryDirectory(prefix='air-pch-wire-') as w:
    os.chdir(w)
    h=Path('h.h');h.write_text('#define F(x) ((x)+2)\n#define UNUSED(x) ((x)+9)\nconst char *v="hello";\n')
    Path('u.c').write_text('int z=F(5);\n')
    sp.run([cc,'-x','c-header','h.h','-o','good.pch'],check=True,capture_output=True)
    b=Path('good.pch').read_bytes();assert b[:8]==b'AIRPCH\x03\x00' and checksum(b[:-4])==u(b,len(b)-4)
    dictlen=u(b,12);natom=16+dictlen;alen=natom+4;av=alen+4;bodylen=av+u(b,alen);body=bodylen+4
    src_count=body+4+u(b,body)+4
    # Change fields from real compiler output; refreshing the checksum makes
    # these assertions exercise decoding rather than checksum rejection.
    cases=[(8,0xffffffff),(12,0xffffffff),(16,0xffffffff),(natom,0xffffffff),(alen,0xffffffff),
           (av,255),(av+4,0xffffffff),(av+8,0xffffffff),(av+16,0xffffffff),
           (bodylen,0xffffffff),(body,0xffffffff),(src_count,0xffffffff),(src_count+4,0xffffffff)]
    for i,word in cases:
        damaged=bytearray(b);struct.pack_into('<I',damaged,i,word)
        struct.pack_into('<I',damaged,len(damaged)-4,checksum(damaged[:-4]))
        Path('bad.pch').write_bytes(damaged)
        q=sp.run([cc,'-include-pch','bad.pch','-c','u.c','-o','u.o'],capture_output=True,timeout=10)
        assert q.returncode==1 and b'AIR PCH' in q.stderr,(i,word,q.returncode,q.stderr)
    # Even a body that is never expanded must validate every compact token ID.
    # Walk the bounded sections of this real, fixed test artifact to the last
    # replacement token of its second definition, then refresh the checksum.
    pos=src_count+4
    for _ in range(u(b,src_count)):
        pos+=20;pos+=4+u(b,pos)+8
    qcount=u(b,pos);pos+=4
    for _ in range(qcount):
        result=u(b,pos+16);pos+=20+(20 if result else 0)
    deps=u(b,pos);pos+=4+4*deps
    pos+=4 # counter
    assert u(b,pos)==2
    pos+=8 # count and action section length
    assert u(b,pos)==0
    pos+=8+12*u(b,pos+4)
    assert u(b,pos)==0
    target=pos+8+12*(u(b,pos+4)-1)
    for word in (0,u(b,natom)+1):
        damaged=bytearray(b);struct.pack_into('<I',damaged,target,word)
        struct.pack_into('<I',damaged,len(damaged)-4,checksum(damaged[:-4]))
        Path('bad.pch').write_bytes(damaged)
        q=sp.run([cc,'-include-pch','bad.pch','-c','u.c','-o','u.o'],capture_output=True,timeout=10)
        assert q.returncode==1 and b'AIR PCH' in q.stderr,(word,q.returncode,q.stderr)
    # Named nonregular inputs are rejected without waiting for a writer.
    os.mkfifo('pipe.h')
    q=sp.run([cc,'-x','c-header','pipe.h','-o','pipe.pch'],capture_output=True,timeout=5)
    assert q.returncode==1 and b'bounded regular header' in q.stderr and not Path('pipe.pch').exists()
    # Creation is deterministic with a fixed compiler, context and inputs.
    sp.run([cc,'-x','c-header','h.h','-o','repeat.pch'],check=True,capture_output=True)
    assert Path('repeat.pch').read_bytes()==b
    # Both empty token dictionary and macro-only prefix remain legal.
    for header,unit in [('', 'int z;'),('#define A 3\n','int z=A;')]:
        h.write_text(header);Path('u.c').write_text(unit)
        for args in (['-x','c-header','h.h','-o','good.pch'],['-include-pch','good.pch','-c','u.c','-o','u.o']):
            sp.run([cc,*args],check=True,capture_output=True)
print('AIR PCH: 15 structurally invalid wire cases refused; empty and macro-only prefixes accepted')
