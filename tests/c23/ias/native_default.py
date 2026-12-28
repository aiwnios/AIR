#!/usr/bin/env python3
"""Native x64 driver gate: no external assembler, without -fintegrated-as."""
import os
from pathlib import Path
import re
import shutil
import subprocess as sp
import sys
import tempfile

ROOT=Path(__file__).resolve().parents[3]
CC=Path(sys.argv[1]).resolve()

def main():
    with tempfile.TemporaryDirectory(prefix="air-native-ias-") as tmp:
        d=Path(tmp)
        guard=d/"guard"
        guard.mkdir()
        trap=guard/"as"
        marker=d/"trap"
        trap.write_text(f"#!/bin/sh\necho invoked >> '{marker}'\nexit 91\n")
        trap.chmod(0o755)
        for name in ("x86_64-linux-gnu-as","x86_64-pc-linux-gnu-as"):
            (guard/name).symlink_to(trap)
        env=dict(os.environ,AIRCC_AS=str(trap),PATH=str(guard)+os.pathsep+os.environ["PATH"])
        trace=bool(shutil.which("strace")) and sp.run(
            ["strace","-o",str(d/"probe"),"--","true"],capture_output=True).returncode==0
        count=0
        def air(*args,fail=False):
            nonlocal count
            count+=1
            log=d/f"exec-{count}.log"
            cmd=[str(CC),*map(str,args)]
            if trace:
                cmd=["strace","-f","-qq","-e","trace=execve,execveat","-s","4096","-o",str(log),"--",*cmd]
            r=sp.run(cmd,cwd=d,env=env,capture_output=True,text=True,timeout=120)
            assert bool(r.returncode)==fail,(args,r.stderr)
            assert not marker.exists(),(args,marker.read_text())
            if trace:
                for line in log.read_text().splitlines():
                    m=re.search(r'execve\("([^"]+)"',line)
                    if m:
                        path=Path(m[1]).name
                        assert not re.fullmatch(r"(?:[\w.+-]+-)?as(?:-\d+(?:\.\d+)*)?",path),line
                        assert path not in ("llvm-mc","as-new") and '"-cc1as"' not in line,line
            return r
        def host(*args):
            return sp.run(list(map(str,args)),cwd=d,check=True,capture_output=True,text=True,timeout=120)

        (d/"macro.S").write_text(r'''
.section .test,"a"
.macro twice x:req,y=4
.ifc \x,5
.byte \x
.else
.byte \y
.endif
.rept 2
.byte \x+\y
.endr
.endm
.set ctr,0
.irp item,5,7,9
twice \item
.byte ctr
.set ctr,ctr+1
.endr
.purgem twice
.macro foo r1 r2
.byte \r1,\r2
.endm
foo 3 4
foo r2=9,r1=8
.if 5 > 3
.byte 77
.endif
.fill 3,2,0x1122
.comm shared,32,16
.local localbuf
.comm localbuf,8,8
.ident "AIR macro gate"
.section .note.GNU-stack,"",@progbits
''')
        air("-c","macro.S","-o","native.o")
        host("gcc","-c","macro.S","-o","oracle.o")
        for arm in ("native","oracle"):
            host("objcopy","-O","binary","-j",".test",arm+".o",arm+".bin")
        assert (d/"native.bin").read_bytes()==(d/"oracle.bin").read_bytes()
        native_syms=host("readelf","-Ws","native.o").stdout
        assert "COM shared" in native_syms and " localbuf" in native_syms,native_syms

        (d/"group.s").write_text(r''' .section .text.helper,"axG",@progbits,helper,comdat
.globl helper
.type helper,@function
helper:
    mov $42,%eax
    ret
.size helper,.-helper
.section .data.rel.ro.helper,"awG",@progbits,helper,comdat
.globl helper_ptr
helper_ptr: .quad helper
.section .note.GNU-stack,"",@progbits
''')
        air("-c","group.s","-o","group1.o")
        air("-c","group.s","-o","group2.o")
        groups=host("readelf","--section-groups","group1.o").stdout
        assert "COMDAT" in groups and ".text.helper" in groups and ".rela.data.rel.ro.helper" in groups,groups
        (d/"caller.c").write_text("extern int helper(void),(*helper_ptr)(void); int main(void){return helper()!=42 || helper_ptr()!=42;}")
        host("gcc","caller.c","group1.o","group2.o","-o","binary")
        host("./binary")

        # The textual output itself retains the measured branch widths. Test
        # default C -c, -S -> IAS, and -S -> independent GNU assembler + link.
        for fixture in ("switch_dispatch","gnu_asm_align","asm_alt_padding","gnu_asm_aux_goto"):
            src=ROOT/"tests/c23/frontend"/(fixture+".c")
            # GNU .S output gets an independent link/run oracle as well.
            for level in ("-O0","-O2"):
                air(level,"-w",src,"-o","binary")
                host("./binary")
                air(level,"-w","-S",src,"-o","generated.s")
                air("-c","generated.s","-o","native.o")
                host("gcc","native.o","-o","binary")
                host("./binary")
                host("gcc","generated.s","-o","binary")
                host("./binary")
        (d/"raw.s").write_text(".text\n.globl raw_fn\n.type raw_fn,@function\nraw_fn:\n"
                               "mov $42,%eax\nret\n.size raw_fn,.-raw_fn\n")
        air("-g","-Wa,--noexecstack","-Wa,-mrelax-relocations=no","-c","raw.s","-o","native.o")
        assert "raw.s:5" in host("addr2line","-e","native.o","0").stdout
        assert ".note.GNU-stack" in host("readelf","-SW","native.o").stdout
        assert "Assemblair" in air("-Wa,--version","-c","raw.s").stdout
        for bad in (".macro recursive\nrecursive\n.endm\nrecursive\n",
                    ".macro m\n.byte 1\n",
                    ".if 0\n.else\n.else\n.endif\n",
                    ".skip ((end-start)>0)\nstart:\n.byte 1\nend:\n",  # nonconvergent/invalid count
                    ".unsupported_fake_directive\n",
                    ".text\nunknown_assembler_instruction\n"):
            (d/"bad.s").write_text(bad)
            (d/"bad.o").unlink(missing_ok=True)
            result=air("-c","bad.s","-o","bad.o",fail=True)
            assert result.stderr and not (d/"bad.o").exists(),result.stderr
        print(f"{count} default native IAS calls; trap untouched; exec tracing={'yes' if trace else 'no'}; GNU oracles exact")
if __name__=="__main__":
    main()
