"""Private staging and publication for the two native HolyC library tools."""
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess as sp
import tempfile

ROOT = Path(__file__).resolve().parents[2]
SYM = re.compile(rb"[A-Za-z_][A-Za-z0-9_]{0,62}\Z")


def legacy_exports(path):
    """Consume only the known function-export shape of this build's Cmp BIN."""
    data = path.read_bytes()
    if len(data) < 64 or data[:2] != b"\xeb\x1e" or data[4:8] != b"X86\0":
        raise ValueError("expected a native x86-64 Cmp image")
    text_end, size = struct.unpack_from("<QQ", data, 16)
    if size != len(data) or not 32 < text_end < size - 31:
        raise ValueError("bad native Cmp image size")
    names = set()
    p = text_end
    while p < size - 31 and data[p]:
        if data[p] != 16 or p + 5 >= size - 31:  # IET_REL32_EXPORT
            raise ValueError("module has initializers, data, or nonlocal/runtime relocations")
        offset, = struct.unpack_from("<I", data, p + 1)
        end = data.find(b"\0", p + 5, size - 31)
        n = data[p + 5:end] if end >= 0 else b""
        if not SYM.fullmatch(n) or n in names or offset >= text_end - 32:
            raise ValueError("bad native Cmp symbol")
        names.add(n)
        p = end + 1
    if not names or p != size - 32:
        raise ValueError("incomplete native Cmp export table")
    return names


def stage_module(work, boot, source, include_files=()):
    for name in ("Src", "Doc", "God"):
        (work / name).symlink_to(ROOT / name)
    # Older trees load the assembler from Src; newer ones use this subtree.
    asm = Path("compiler/holyc/asm")
    if (ROOT / asm).is_dir():
        (work / asm.parent).mkdir(parents=True)
        (work / asm).symlink_to(ROOT / asm, target_is_directory=True)
    shutil.copyfile(boot / "HCRT2.BIN", work / "HCRT2.BIN")
    for extra in include_files:
        shutil.copyfile(extra, work / Path(extra).name)
    staged_source = work / "Module.HC"
    shutil.copyfile(source, staged_source)
    (work / "Build.HC").write_text('ExitAiwnios(Cmp("Module.HC",NULL,"Module.BIN")!=0);\n')
    return staged_source


SUPPORTED_FORMATS = {
    ".airbc": "airbc",
    ".bin": "bin",
    ".so": "so",
    ".a": "a",
    ".dll": "dll",
    ".lib": "lib",
    ".wasm": "wasm",
}


def resolve_format(out_path, explicit=None):
    """Normalize target packaging format from an explicit flag or file suffix."""
    if explicit:
        key = explicit.lower().lstrip(".")
        if key in SUPPORTED_FORMATS.values():
            return key
        raise ValueError(f"unsupported HCRT format: {explicit}")
    ext = out_path.suffix.lower()
    if ext not in SUPPORTED_FORMATS:
        raise ValueError(
            f"cannot infer format from {out_path.name}; expected one of "
            + ", ".join(sorted(SUPPORTED_FORMATS))
        )
    return SUPPORTED_FORMATS[ext]


def capture_environment(key, stage, lto_mode="full", lto_format=None,
                        lto_out=None, pgo_profile=None, i64_exports=None,
                        extended=False):
    env = dict(os.environ, SDL_VIDEODRIVER="dummy", SDL_AUDIODRIVER="dummy")
    # Only the selected writer may be armed by our private Cmp process.
    env.pop("AIWN_HOLYC_ELF_OUTPUT", None)
    env.pop("AIWN_HOLYC_WASM_OUTPUT", None)
    env.pop("AIWN_HOLYC_WIN64_OUTPUT", None)
    env.pop("AIWN_HOLYC_ELF_I64_EXPORT", None)
    env.pop("AIWN_HOLYC_ELF_I64_V2_UNARY", None)
    env.pop("AIWN_HOLYC_ELF_I64_V2_BINARY", None)
    env.pop("AIWN_HCRT_LTO_OUT", None)
    env.pop("AIWN_HCRT_LTO_FORMAT", None)
    env.pop("AIWN_HCRT_PGO_PROFILE", None)
    env.pop("AIWN_HOLYC_ELF_EXTENDED", None)
    env.pop("AIWN_HOLYC_SYSV_AGGREGATES", None)
    if extended:
        env["AIWN_HOLYC_ELF_EXTENDED"] = "1"
        env["AIWN_HOLYC_SYSV_AGGREGATES"] = "1"
    if i64_exports:
        unary, binary = i64_exports
        env["AIWN_HOLYC_ELF_I64_V2_UNARY"] = unary
        env["AIWN_HOLYC_ELF_I64_V2_BINARY"] = binary
    # Never rely on legacy AIWNIOS_IMPORT_SYMS patching unless explicitly
    # targeting a legacy external .BIN image.
    env.pop("AIWNIOS_IMPORT_SYMS", None)
    if key:
        env[key] = str(stage)
    if lto_mode in ("thin", "full"):
        env["AIWN_HCRT_STOCK_LINK"] = "merged" if lto_mode == "full" else "indexed"
    if lto_format:
        env["AIWN_HCRT_LTO_FORMAT"] = lto_format
    if lto_out is not None:
        env["AIWN_HCRT_LTO_OUT"] = str(lto_out)
    if pgo_profile is not None:
        env["AIWN_HCRT_PGO_PROFILE"] = str(pgo_profile)
    return env


def run_capture(aiwnios, work, stage, env, description, options=()):
    p = sp.run([aiwnios, *options, "-dc", "Build.HC"], cwd=work, env=env,
               stdout=sp.PIPE, stderr=sp.STDOUT, timeout=100, check=False)
    if p.returncode or b"Errs:0" not in p.stdout or not stage.is_file():
        raise ValueError(f"compiler did not produce {description}:\n" +
                         p.stdout[-1800:].decode("utf-8", "replace"))
    return stage.read_bytes()


def publish_exclusive(data, dest):
    """Publish a complete file without following or replacing an existing name."""
    with tempfile.NamedTemporaryFile(dir=dest.parent) as tmp:
        tmp.write(data)
        tmp.flush()
        os.link(tmp.name, dest)


def package_libtempleos(aiwnios, boot, source, out_path, fmt=None,
                        lto_mode="full", pgo_profile=None,
                        include_files=(), i64_exports=None, extended=False,
                        extra_objects=(), wasm_export="LT_Invoke",
                        cc="cc", ar="ar",
                        mingw_cc="x86_64-w64-mingw32-gcc",
                        mingw_ar="x86_64-w64-mingw32-ar", wasm_lto=False):
    """Package a HolyC module (e.g. libtempleos) into a supported HCRT format.

    Supported formats: .so, .a, .BIN, .dll, .lib, .airbc and .wasm.  The
    .wasm output goes through AIR's Wasm backend. By default it emits one
    selected public HolyC function. wasm_lto emits all linked exports.  All modern formats bypass legacy AIWNIOS_IMPORT_SYMS
    runtime patching.
    """
    target_fmt = resolve_format(out_path, fmt)
    if wasm_lto and target_fmt != "wasm":
        raise ValueError("--wasm-lto requires .wasm output")
    if out_path.exists():
        raise ValueError(f"output already exists: {out_path}")

    with tempfile.TemporaryDirectory(prefix="aiwn-libtempleos-") as temp:
        work = Path(temp)
        stage_module(work, boot, source, include_files)
        options = []
        if target_fmt == "bin":
            env = capture_environment(None, work / "Module.BIN",
                                      lto_mode="off", pgo_profile=pgo_profile)
            data = run_capture(aiwnios, work, work / "Module.BIN", env,
                               "a legacy HCRT .BIN image", options)
        elif target_fmt == "airbc":
            stage_out = work / f"staged.{target_fmt}"
            env = capture_environment(None, stage_out, lto_mode=lto_mode,
                                      lto_format=target_fmt, lto_out=stage_out,
                                      pgo_profile=pgo_profile, extended=extended)
            data = run_capture(aiwnios, work, stage_out, env,
                               f"a {target_fmt.upper()} HCRT LTO artifact", options)
        elif target_fmt == "wasm":
            stage_out = work / "module.wasm"
            if wasm_lto:
                env = capture_environment(None, stage_out, lto_mode=lto_mode,
                                          lto_format="wasm", lto_out=stage_out,
                                          pgo_profile=pgo_profile, extended=extended)
            else:
                env = capture_environment("AIWN_HOLYC_WASM_OUTPUT", stage_out,
                                          lto_mode=lto_mode, pgo_profile=pgo_profile)
                env["AIWN_HOLYC_WASM_EXPORT"] = wasm_export
            data = run_capture(aiwnios, work, stage_out, env,
                               "a WebAssembly module", options)
        elif target_fmt in ("so", "a"):
            stage_obj = work / "staged.o"
            env = capture_environment("AIWN_HOLYC_ELF_OUTPUT", stage_obj,
                                      lto_mode=lto_mode, lto_format=target_fmt,
                                      pgo_profile=pgo_profile,
                                      i64_exports=i64_exports if target_fmt == "so" else None,
                                      extended=extended)
            run_capture(aiwnios, work, stage_obj, env, "an ELF relocatable object", options)
            stage_out = work / f"libtempleos.{target_fmt}"
            if target_fmt == "so":
                cmd = [cc, "-nostdlib", "-shared", "-o", str(stage_out), str(stage_obj),
                       *map(str, extra_objects)]
            else:
                cmd = [ar, "rcs", str(stage_out), str(stage_obj),
                       *map(str, extra_objects)]
            lp = sp.run(cmd, cwd=work, stdout=sp.PIPE, stderr=sp.STDOUT,
                        timeout=60, check=False)
            if lp.returncode or not stage_out.is_file():
                raise ValueError(f"{target_fmt} packaging failed:\n" +
                                 lp.stdout[-1800:].decode("utf-8", "replace"))
            data = stage_out.read_bytes()
        elif target_fmt in ("dll", "lib"):
            stage_obj = work / "staged.obj"
            env = capture_environment("AIWN_HOLYC_WIN64_OUTPUT", stage_obj,
                                      lto_mode=lto_mode, lto_format=target_fmt,
                                      pgo_profile=pgo_profile)
            run_capture(aiwnios, work, stage_obj, env, "a Win64 PE/COFF object")
            stage_out = work / f"templeos.{target_fmt}"
            if target_fmt == "dll":
                cmd = [mingw_cc, "-nostdlib", "-shared", "-Wl,--entry=0",
                       "-Wl,--no-insert-timestamp", "-o", str(stage_out),
                       str(stage_obj)]
            else:
                cmd = [mingw_ar, "rcs", str(stage_out), str(stage_obj)]
            lp = sp.run(cmd, cwd=work, stdout=sp.PIPE, stderr=sp.STDOUT,
                        timeout=60, check=False)
            if lp.returncode or not stage_out.is_file():
                raise ValueError(f"{target_fmt} packaging failed:\n" +
                                 lp.stdout[-1800:].decode("utf-8", "replace"))
            data = stage_out.read_bytes()
        else:
            raise ValueError(f"unhandled format: {target_fmt}")

        publish_exclusive(data, out_path)
    return target_fmt


def main():
    import argparse
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--aiwnios", required=True, type=Path)
    parser.add_argument("--boot", required=True, type=Path)
    parser.add_argument("-o", "--output", required=True, type=Path,
                        help="output libtempleos artifact (.so/.a/.BIN/.dll/.lib/.airbc)")
    parser.add_argument("--format", choices=sorted(SUPPORTED_FORMATS.values()),
                        help="explicit target format (defaults to output suffix)")
    parser.add_argument("--lto", choices=("off", "thin", "full"), default="full",
                        help="HCRT AIRBC LTO mode (default: full)")
    parser.add_argument("--pgo-profile", type=Path,
                        help="optional AIPGO001 profile for hot/cold function ordering")
    parser.add_argument("--include-file", action="append", default=[], type=Path,
                        help="extra HolyC header staged beside the module (repeatable)")
    parser.add_argument("--i64-exports", nargs=2, metavar=("UNARY", "BINARY"),
                        help="publish a v2 native late-load manifest for .so output")
    parser.add_argument("--extended", action="store_true",
                        help="allow the extended native HolyC capture subset")
    parser.add_argument("--wasm-lto", action="store_true",
                        help="link retained HolyC functions into one import-free Wasm32 module")
    parser.add_argument("--wasm-export", default="LT_Invoke",
                        help="public HolyC function exported by .wasm output")
    parser.add_argument("--extra-object", action="append", default=[], type=Path,
                        help="extra native object for .a/.so output (repeatable)")
    parser.add_argument("--cc", default="cc")
    parser.add_argument("--ar", default="ar")
    parser.add_argument("--mingw-cc", default="x86_64-w64-mingw32-gcc")
    parser.add_argument("--mingw-ar", default="x86_64-w64-mingw32-ar")
    parser.add_argument("source", type=Path)
    args = parser.parse_args()
    try:
        package_libtempleos(
            args.aiwnios.resolve(strict=True),
            args.boot.resolve(strict=True),
            args.source.resolve(strict=True),
            args.output.absolute(),
            fmt=args.format,
            lto_mode=args.lto,
            pgo_profile=args.pgo_profile.resolve(strict=True) if args.pgo_profile else None,
            include_files=args.include_file,
            i64_exports=args.i64_exports,
            extended=args.extended,
            extra_objects=args.extra_object,
            wasm_export=args.wasm_export,
            wasm_lto=args.wasm_lto,
            cc=args.cc,
            ar=args.ar,
            mingw_cc=args.mingw_cc,
            mingw_ar=args.mingw_ar,
        )
    except (OSError, ValueError, sp.TimeoutExpired) as e:
        parser.exit(1, f"HolyC library: {e}\n")


if __name__ == "__main__":
    main()
