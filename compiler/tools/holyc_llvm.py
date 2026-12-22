#!/usr/bin/env python3
"""Emit real LLVM bitcode from an admitted native HolyC translation unit."""
import argparse
import os
from pathlib import Path
import platform
import re
import struct
import subprocess
import tempfile

from holyc_library import SYM, capture_environment, publish_exclusive, run_capture, stage_module

BC_MAGIC = b"BC\xc0\xde"


def check_cmp_image(path, ir):
    """Reject top-level code/data and native references missing from the LLVM module."""
    data = path.read_bytes()
    if len(data) < 64 or data[:2] != b"\xeb\x1e" or data[4:8] != b"X86\0":
        raise ValueError("the validator needs the paired native x86-64 Cmp image")
    end, size = struct.unpack_from("<QQ", data, 16)
    if size != len(data) or not 32 < end < size - 31:
        raise ValueError("invalid native Cmp image size")
    exports = set()
    imports = set(re.findall(rb"^(?:declare i64 |)(?:@)([A-Za-z_][A-Za-z0-9_]*)(?:\(| = external global )",
                             ir, flags=re.MULTILINE))
    expected = set(re.findall(rb"^define i64 @([A-Za-z_][A-Za-z0-9_]*)\(", ir, flags=re.MULTILINE))
    p = end
    while p < size - 32:
        kind = data[p]
        if kind not in (8, 9, 10, 11, 16):
            raise ValueError(f"unrepresentable Cmp record {kind}: initializers, data or native relocation")
        width = 8 if kind in (10, 11) else 4
        if p + (5 if kind == 16 else 9) >= size - 32:
            raise ValueError("truncated Cmp record")
        offset, = struct.unpack_from("<I", data, p + 1)
        if offset + (1 if kind == 16 else width) > end - 32:
            raise ValueError("native Cmp record is out of bounds")
        p += 5 if kind == 16 else 9
        stop = data.find(b"\0", p, size - 32)
        name = data[p:stop] if stop >= 0 else b""
        if not SYM.fullmatch(name):
            raise ValueError("invalid symbol in native Cmp record")
        if kind == 16:
            if name in exports:
                raise ValueError("duplicate export in native Cmp image")
            exports.add(name)
        elif name not in imports:
            raise ValueError(f"native Cmp reference has no supported LLVM import: {name.decode()}")
        p = stop + 1
    if p != size - 32 or data[p] or exports != expected or not exports:
        raise ValueError("native Cmp and LLVM public names do not agree")


def emit(aiwnios, boot, source, output, clang, opt, lto, textual):
    if platform.system() != "Linux" or platform.machine() not in ("x86_64", "amd64"):
        raise ValueError("the HolyC LLVM pilot is only for Linux x86-64")
    if output.exists():
        raise ValueError(f"output already exists: {output}")
    with tempfile.TemporaryDirectory(prefix="aiwn-holyc-llvm-") as temp:
        work = Path(temp)
        stage_module(work, boot, source)
        ir = work / "module.ll"
        env = capture_environment("AIWN_HOLYC_LLVM_OUTPUT", ir, lto_mode="off")
        for key in ("AIWN_HCRT_STOCK_LINK", "AIWN_HCRT_VM_LINK", "AIWN_HCRT_VM_UNITS",
                    "AIWN_BLOCK_AOT_INLINE", "AIWN_BLOCK_JIT_INLINE", "AIWN_BOOT_OVERRIDE"):
            env.pop(key, None)
        raw_ir = run_capture(aiwnios, work, ir, env, "LLVM IR (requires an enabled, paired build)")
        check_cmp_image(work / "Module.BIN", raw_ir)
        bitcode = work / "module.bc"
        cmd = [clang, "--target=x86_64-unknown-linux-gnu", "-x", "ir", "-c", "-emit-llvm",
               "-O" + opt, ir, "-o", bitcode]
        if lto != "off":
            cmd.append("-flto=" + lto)
        p = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=60, check=False)
        if p.returncode or not bitcode.is_file():
            raise ValueError("LLVM rejected HolyC AIR lowering:\n" +
                             p.stdout[-1800:].decode("utf-8", "replace"))
        bits = bitcode.read_bytes()
        if not bits.startswith(BC_MAGIC):
            raise ValueError("LLVM tool did not produce native LLVM bitcode")
        publish_exclusive(raw_ir if textual else bits, output)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--aiwnios", type=Path, required=True)
    parser.add_argument("--boot-dir", type=Path, required=True)
    parser.add_argument("--clang", default=os.environ.get("AIRCC_CLANG", "clang"))
    parser.add_argument("-O", choices=("0", "1", "2", "3"), default="2")
    parser.add_argument("-emit-llvm", action="store_true", required=True)
    stages = parser.add_mutually_exclusive_group(required=True)
    stages.add_argument("-c", action="store_true")
    stages.add_argument("-S", action="store_true")
    parser.add_argument("-flto", choices=("full", "thin", "off"), default="off")
    parser.add_argument("source", type=Path)
    parser.add_argument("-o", type=Path, required=True)
    args = parser.parse_args()
    if args.S and args.flto != "off":
        parser.error("LTO summary requires -c, not -S")
    try:
        emit(args.aiwnios.resolve(), args.boot_dir.resolve(), args.source, args.o,
             args.clang, args.O, args.flto, args.S)
    except (OSError, ValueError, subprocess.SubprocessError) as err:
        parser.exit(1, f"holyc_llvm: {err}\n")


if __name__ == "__main__":
    main()
