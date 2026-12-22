#!/usr/bin/env python3
"""Compile a trusted, freestanding fixed-I64 HolyC module to Win64 PE/COFF."""
import argparse
from pathlib import Path
import platform
import struct
import subprocess as sp
import tempfile

from holyc_library import (
    SYM, capture_environment, legacy_exports, publish_exclusive, run_capture, stage_module,
)

IMAGE_FILE_MACHINE_AMD64 = 0x8664
IMAGE_REL_AMD64_REL32 = 0x0004
IMAGE_SYM_CLASS_EXTERNAL = 2
IMAGE_SYM_CLASS_STATIC = 3
IMAGE_SYM_DTYPE_FUNCTION = 0x0020


def coff_functions(data):
    """Cross-check names, relocations, and exports in the Win64 PE/COFF object."""
    if len(data) < 20:
        raise ValueError("truncated COFF header")
    machine, nsec, _ts, symoff, nsyms, opthdr, _chars = struct.unpack_from("<HHIIIHH", data, 0)
    if machine != IMAGE_FILE_MACHINE_AMD64 or opthdr != 0 or nsec != 2 or not nsyms:
        raise ValueError("expected a Win64 AMD64 PE/COFF relocatable object")
    if 20 + nsec * 40 > len(data):
        raise ValueError("bad COFF section header bounds")
    sections = []
    for i in range(nsec):
        raw_name, vsize, vaddr, szraw, ptrraw, ptrrel, _ptrln, nrel, _nln, chars = (
            struct.unpack_from("<8sIIIIIIHHI", data, 20 + i * 40)
        )
        if vsize or vaddr or (szraw and ptrraw + szraw > len(data)):
            raise ValueError("bad COFF section bounds")
        sections.append((raw_name.rstrip(b"\0"), szraw, ptrraw, ptrrel, nrel, chars))
    if sections[0][0] != b".text" or sections[1][0] != b".drectve":
        raise ValueError("unexpected COFF section layout")
    text_len, _text_ptr, rel_ptr, nrel, _ = sections[0][1:]
    dir_len, dir_ptr = sections[1][1], sections[1][2]
    if nrel and (rel_ptr + nrel * 10 > len(data)):
        raise ValueError("bad COFF relocation bounds")
    sym_bytes = nsyms * 18
    str_off = symoff + sym_bytes
    if str_off + 4 > len(data):
        raise ValueError("bad COFF symbol/string table bounds")
    str_size, = struct.unpack_from("<I", data, str_off)
    if str_size < 4 or str_off + str_size > len(data):
        raise ValueError("bad COFF string table size")

    names = set()
    publics = set()
    sym_info = []
    for i in range(nsyms):
        raw_name, val, secnum, symtype, sclass, naux = struct.unpack_from(
            "<8sIhHBB", data, symoff + i * 18
        )
        if naux != 0 or secnum != 1 or symtype != IMAGE_SYM_DTYPE_FUNCTION:
            raise ValueError("unexpected COFF symbol record")
        if sclass not in (IMAGE_SYM_CLASS_EXTERNAL, IMAGE_SYM_CLASS_STATIC):
            raise ValueError("unexpected COFF storage class")
        z, off = struct.unpack_from("<II", raw_name, 0)
        if z == 0:
            if off < 4 or off >= str_size:
                raise ValueError("bad COFF string table reference")
            end = data.find(b"\0", str_off + off, str_off + str_size)
            if end < 0:
                raise ValueError("unterminated COFF symbol name")
            sym = data[str_off + off:end]
        else:
            sym = raw_name.split(b"\0", 1)[0]
        if not SYM.fullmatch(sym) or sym in names or val >= text_len:
            raise ValueError("bad COFF function symbol")
        names.add(sym)
        if sclass == IMAGE_SYM_CLASS_EXTERNAL:
            publics.add(sym)
        sym_info.append((sym, sclass))

    if not publics:
        raise ValueError("COFF object exports no public functions")

    for i in range(nrel):
        vaddr, symidx, rtype = struct.unpack_from("<IIH", data, rel_ptr + i * 10)
        if rtype != IMAGE_REL_AMD64_REL32 or symidx >= nsyms or vaddr + 4 > text_len:
            raise ValueError("bad COFF relocation entry")
        if sym_info[symidx][1] != IMAGE_SYM_CLASS_STATIC:
            raise ValueError("COFF relocation target is not a private module function")

    directives = data[dir_ptr:dir_ptr + dir_len].split()
    exported = set()
    for tok in directives:
        if not tok.startswith(b"-export:"):
            raise ValueError("unexpected COFF .drectve directive")
        exported.add(tok[len(b"-export:"):])
    if exported != publics:
        raise ValueError("COFF .drectve exports disagree with external symbols")
    return names


def compile_win64(aiwnios, boot, source, obj_out, dll_out=None, implib_out=None,
                  lib_out=None, lto_mode="full", pgo_profile=None,
                  include_files=(),
                  mingw_cc="x86_64-w64-mingw32-gcc",
                  mingw_ar="x86_64-w64-mingw32-ar"):
    if platform.system() != "Linux" or platform.machine() != "x86_64":
        raise ValueError("host compiler requires native Linux x86-64")
    if obj_out.suffix != ".obj" or obj_out.exists():
        raise ValueError("object output must be a new .obj file")
    if dll_out is not None and (dll_out.suffix != ".dll" or dll_out.exists()):
        raise ValueError("DLL output must be a new .dll file")
    if implib_out is not None and (not implib_out.name.endswith(".a") or implib_out.exists()):
        raise ValueError("import archive output must be a new .a/.dll.a file")
    if implib_out is not None and dll_out is None:
        raise ValueError("--implib requires --dll")
    if lib_out is not None and (lib_out.suffix != ".lib" or lib_out.exists()):
        raise ValueError("static library output must be a new .lib file")

    with tempfile.TemporaryDirectory(prefix="aiwn-holycwin64-") as temp:
        work = Path(temp)
        stage_module(work, boot, source, include_files)
        stage_obj = work / "staged.obj"
        env = capture_environment(
            "AIWN_HOLYC_WIN64_OUTPUT", stage_obj,
            lto_mode=lto_mode,
            lto_format="dll" if dll_out is not None else ("lib" if lib_out is not None else None),
            pgo_profile=pgo_profile,
        )
        obj_bytes = run_capture(aiwnios, work, stage_obj, env, "a Win64 PE/COFF object")
        if coff_functions(obj_bytes) != legacy_exports(work / "Module.BIN"):
            raise ValueError("Win64 COFF capture and native Cmp function names disagree")

        dll_bytes = None
        implib_bytes = None
        if dll_out is not None:
            stage_dll = work / dll_out.name
            stage_implib = work / (implib_out.name if implib_out is not None else "staged.dll.a")
            link_cmd = [
                mingw_cc,
                "-nostdlib",
                "-shared",
                "-Wl,--entry=0",
                "-Wl,--no-insert-timestamp",
                "-Xlinker", "--out-implib", "-Xlinker", str(stage_implib),
                "-o", str(stage_dll),
                str(stage_obj),
            ]
            lp = sp.run(link_cmd, cwd=work, stdout=sp.PIPE, stderr=sp.STDOUT,
                        timeout=60, check=False)
            if lp.returncode or not stage_dll.is_file() or not stage_implib.is_file():
                raise ValueError("MinGW link failed:\n" +
                                 lp.stdout[-1800:].decode("utf-8", "replace"))
            dll_bytes = stage_dll.read_bytes()
            implib_bytes = stage_implib.read_bytes()

        lib_bytes = None
        if lib_out is not None:
            stage_lib = work / lib_out.name
            ar_cmd = [mingw_ar, "rcs", str(stage_lib), str(stage_obj)]
            ap = sp.run(ar_cmd, cwd=work, stdout=sp.PIPE, stderr=sp.STDOUT,
                        timeout=60, check=False)
            if ap.returncode or not stage_lib.is_file():
                raise ValueError("MinGW archive failed:\n" +
                                 ap.stdout[-1800:].decode("utf-8", "replace"))
            lib_bytes = stage_lib.read_bytes()

        publish_exclusive(obj_bytes, obj_out)
        if dll_out is not None:
            publish_exclusive(dll_bytes, dll_out)
        if implib_out is not None:
            publish_exclusive(implib_bytes, implib_out)
        if lib_out is not None:
            publish_exclusive(lib_bytes, lib_out)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--aiwnios", required=True, type=Path)
    parser.add_argument("--boot", required=True, type=Path)
    parser.add_argument("-o", "--obj", required=True, type=Path,
                        help="output Win64 PE/COFF relocatable object (.obj)")
    parser.add_argument("--dll", type=Path,
                        help="optional packaged Win64 PE32+ DLL (.dll)")
    parser.add_argument("--implib", type=Path,
                        help="optional MinGW import archive (.dll.a), requires --dll")
    parser.add_argument("--lib", type=Path,
                        help="optional Win64 static COFF archive (.lib)")
    parser.add_argument("--lto", choices=("off", "thin", "full"), default="full",
                        help="HCRT AIRBC LTO mode (default: full)")
    parser.add_argument("--include-file", action="append", default=[], type=Path,
                        help="extra HolyC header staged beside the module (repeatable)")
    parser.add_argument("--pgo-profile", type=Path,
                        help="optional AIPGO001 profile for hot/cold function ordering")
    parser.add_argument("--mingw-cc", default="x86_64-w64-mingw32-gcc",
                        help="MinGW x86_64 C compiler/linker driver for DLL packaging")
    parser.add_argument("--mingw-ar", default="x86_64-w64-mingw32-ar",
                        help="MinGW x86_64 archiver for static .lib packaging")
    parser.add_argument("source", type=Path)
    args = parser.parse_args()
    try:
        compile_win64(
            args.aiwnios.resolve(strict=True),
            args.boot.resolve(strict=True),
            args.source.resolve(strict=True),
            args.obj.absolute(),
            args.dll.absolute() if args.dll else None,
            args.implib.absolute() if args.implib else None,
            args.lib.absolute() if args.lib else None,
            args.lto,
            args.pgo_profile.resolve(strict=True) if args.pgo_profile else None,
            args.include_file,
            args.mingw_cc,
            args.mingw_ar,
        )
    except (OSError, ValueError, sp.TimeoutExpired) as e:
        parser.exit(1, f"HolyC Win64: {e}\n")


if __name__ == "__main__":
    main()
