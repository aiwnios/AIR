#!/usr/bin/env python3
"""Compare the production IAS API's Linux- and Windows-hosted x86 ELF output."""
import argparse
import os
from pathlib import Path
import struct
import subprocess as sp

SOURCE = '''
.file 1 "portable-input.s"
.text
.p2align 4
.globl air_sum
.type air_sum,@function
air_sum:
.cfi_startproc
.loc 1 5 0 view -0
  movq oracle_global(%rip),%rax
  addq %rdi,%rax
  ret
.cfi_endproc
.size air_sum,.-air_sum
.section .tdata,"awT",@progbits
.p2align 3
.globl tls_proof
.type tls_proof,@object
tls_proof:
.quad 17
.size tls_proof,.-tls_proof
.section .note.GNU-stack,"",@progbits
.data
.globl end_proof
.type end_proof,@object
.size end_proof,8
end_proof:
.quad 1234'''
HOST = '''
long oracle_global=31;
extern long air_sum(long), end_proof;
extern _Thread_local long tls_proof;
int main(void) {
  return air_sum(11)!=42 || tls_proof!=17 || end_proof!=1234;
}
'''


def require(ok, msg):
    if not ok:
        raise SystemExit(msg)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("native", "win64", "baseline"):
        parser.add_argument("--"+name, type=lambda s: Path(s).resolve(strict=True),
                            required=name != "baseline")
    parser.add_argument("--out", type=lambda s: Path(s).absolute(), required=True)
    parser.add_argument("--wine", default="wine")
    parser.add_argument("--host-cc", default="gcc")
    args = parser.parse_args()
    args.out.mkdir(parents=True, exist_ok=False)
    exe = args.win64.read_bytes()
    require(len(exe)>=64 and exe[:2]==b"MZ", "expected a PE executable")
    pe, = struct.unpack_from("<I", exe, 60)
    require(exe[pe:pe+6]==b"PE\0\0\x64\x86" and exe[pe+24:pe+26]==b"\x0b\x02",
            "expected AMD64 PE32+")
    env = {k:v for k,v in os.environ.items()
           if k not in ("DISPLAY", "WAYLAND_DISPLAY", "XAUTHORITY")}
    env.update(WINEPREFIX=str(args.out/"wine-prefix"), WINEDEBUG="-all",
               WINEDLLOVERRIDES="mscoree,mshtml=", LC_ALL="C")

    def run(label, *cmd, expected=0):
        proc = sp.run(cmd, cwd=args.out, env=env, capture_output=True, timeout=60)
        (args.out/(label+".stdout")).write_bytes(proc.stdout)
        (args.out/(label+".stderr")).write_bytes(proc.stderr)
        require(proc.returncode==expected,
                f"{label}: expected {expected}, got {proc.returncode}: {proc.stderr!r}")
        return proc

    # Valid input tests CRLF, repeated growth, and a final nonterminated
    # statement whose bytes are later checked by the linked C program.
    (args.out/"input.s").write_bytes(b"# " + b"x"*256000 + b"\r\n" +
                                    SOURCE.replace("\n","\r\n").encode())
    (args.out/"embedded-byte.s").write_bytes(b".text\r\n# NUL \0 must be diagnosed\r\n")
    (args.out/"host.c").write_text(HOST)
    run("linux-assemble", args.native, "input.s", "linux.o")
    run("windows-assemble", args.wine, args.win64, "input.s", "windows.o")
    expected = (args.out/"linux.o").read_bytes()
    win = (args.out/"windows.o").read_bytes()
    require(win==expected, "Win64 IAS changes emitted ELF bytes")
    if args.baseline:
        run("baseline-assemble", args.baseline, "input.s", "baseline.o")
        require(expected==(args.out/"baseline.o").read_bytes(), "native ELF bytes differ from baseline")
    require(win[:6]==b"\x7fELF\x02\x01" and win[16:20]==b"\x01\0\x3e\0",
            "expected little-endian ELF64 AMD64 relocatable, not PE/COFF")
    detail = run("object-inspect", "readelf", "-Wrswf", "windows.o").stdout
    for marker in (b"R_X86_64_PC32", b"oracle_global - 4", b"tls_proof", b" FDE "):
        require(marker in detail, f"missing ELF relocation, TLS, or CFI: {marker!r}")
    run("linked", args.host_cc, "host.c", "windows.o", "-o", "result")
    run("executed", args.out/"result")
    for label, runner in (("linux-nul", (args.native,)), ("windows-nul", (args.wine,args.win64))):
        out = label+".o"
        proc = run(label, *runner, "embedded-byte.s", out, expected=1)
        require(b"embedded-byte.s:2: NUL in assembly input" in proc.stderr, f"{label}: lost binary NUL check")
        require(not (args.out/out).stat().st_size, f"{label}: published partial ELF")
    print(f"Win64 IAS: {len(win)} exact ELF bytes, PC32/TLS/CFI, link/run, CRLF/long/NUL/no-final-LF passed")


if __name__ == "__main__":
    main()
