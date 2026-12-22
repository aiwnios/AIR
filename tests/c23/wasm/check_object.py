#!/usr/bin/env python3
"""Relocatable Wasm objects: one-TU and two-TU (cross-TU call) roundtrips
through wasm-ld, compared with a native reference."""
import shutil
import subprocess as sp
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent

NODE_RUN = """
const fs = require('fs');
const b = fs.readFileSync(process.argv[1]);
if (!WebAssembly.validate(b)) { console.error('invalid linked module'); process.exit(1); }
const e = new WebAssembly.Instance(new WebAssembly.Module(b), {}).exports;
const got = [e.entry(5n), e.helper(7n)].map(String).join(' ');
if (got !== process.argv[2]) { console.error('mismatch: ' + got); process.exit(1); }
"""


def run(cmd):
    return sp.run(cmd, capture_output=True, text=True, timeout=180)


def main():
    aircc = Path(sys.argv[1]).resolve()
    cc = sys.argv[2]
    node = shutil.which("node")
    if not node or not shutil.which("wasm-ld"):
        print("SKIP: node or wasm-ld is not installed")
        return 77
    with tempfile.TemporaryDirectory(prefix="air-wasm-obj-") as tmp:
        work = Path(tmp)

        # One TU: object -> wasm-ld -> runnable module.
        obj = work / "object.o"
        p = run([str(aircc), "--target=wasm64-wasi", "-ffreestanding",
                 "--wasm-object", "-c", str(HERE / "object.c"), "-o", str(obj)])
        if p.returncode:
            raise SystemExit("object emission failed:\n" + p.stderr)
        if b"linking" not in obj.read_bytes():
            raise SystemExit("object has no linking section")
        linked = work / "linked.wasm"
        p = run([str(aircc), "--target=wasm64-wasi", "-ffreestanding",
                 "--wasm-object", str(obj), "-o", str(linked)])
        if p.returncode:
            raise SystemExit("wasm-ld link failed:\n" + p.stderr)

        # Two TUs: cross-TU call, linked into one module.
        a_obj, b_obj = work / "a.o", work / "b.o"
        for src, dst in ((HERE / "object_tu_a.c", a_obj), (HERE / "object_tu_b.c", b_obj)):
            p = run([str(aircc), "--target=wasm64-wasi", "-ffreestanding",
                     "--wasm-object", "-c", str(src), "-o", str(dst)])
            if p.returncode:
                raise SystemExit("object emission failed:\n" + p.stderr)
        two = work / "two.wasm"
        p = run([str(aircc), "--target=wasm64-wasi", "-ffreestanding",
                 "--wasm-object", str(a_obj), str(b_obj), "-o", str(two)])
        if p.returncode:
            raise SystemExit("two-TU wasm-ld link failed:\n" + p.stderr)

        # Static data: data symbols + memory-address relocations.
        d_obj = work / "data.o"
        p = run([str(aircc), "--target=wasm64-wasi", "-ffreestanding",
                 "--wasm-object", "-c", str(HERE / "object_data.c"), "-o", str(d_obj)])
        if p.returncode:
            raise SystemExit("data object emission failed:\n" + p.stderr)
        d_mod = work / "data.wasm"
        p = run([str(aircc), "--target=wasm64-wasi", "-ffreestanding",
                 "--wasm-object", str(d_obj), "-o", str(d_mod)])
        if p.returncode:
            raise SystemExit("data object link failed:\n" + p.stderr)
        native_data = work / "native_data"
        p = run([cc, str(HERE / "object_data_main.c"), str(HERE / "object_data.c"),
                 "-o", str(native_data)])
        if p.returncode:
            raise SystemExit("native data reference build failed:\n" + p.stderr)
        expected_data = run([str(native_data)]).stdout.strip()
        p = run([node, "-e", """
const fs = require('fs');
const b = fs.readFileSync(process.argv[1]);
if (!WebAssembly.validate(b)) { console.error('invalid data module'); process.exit(1); }
const e = new WebAssembly.Instance(new WebAssembly.Module(b), {}).exports;
const a = e.get(), s = e.sum(), f = e.first(), d = e.touch(), g = e.touch();
const h = e.read_g(), j = e.first_msg();
const got = [a, s, f, d, g, h, j].map(String).join(' ');
if (got !== process.argv[2]) { console.error('data mismatch: ' + got); process.exit(1); }
""", str(d_mod), expected_data])
        if p.returncode:
            raise SystemExit(p.stderr or p.stdout)

        # Cross-TU data symbols (undefined data symbol entries).
        ext_objs = []
        for src in ("object_ext_a.c", "object_ext_b.c"):
            o = work / (src + ".o")
            p = run([str(aircc), "--target=wasm64-wasi", "-ffreestanding",
                     "--wasm-object", "-c", str(HERE / src), "-o", str(o)])
            if p.returncode:
                raise SystemExit("ext object emission failed:\n" + p.stderr)
            ext_objs.append(str(o))
        ext_mod = work / "ext.wasm"
        p = run([str(aircc), "--target=wasm64-wasi", "-ffreestanding",
                 "--wasm-object", *ext_objs, "-o", str(ext_mod)])
        if p.returncode:
            raise SystemExit("cross-TU data link failed:\n" + p.stderr)
        native_ext = work / "native_ext"
        p = run([cc, str(HERE / "object_ext_main.c"), str(HERE / "object_ext_a.c"),
                 str(HERE / "object_ext_b.c"), "-o", str(native_ext)])
        if p.returncode:
            raise SystemExit("native ext reference build failed:\n" + p.stderr)
        expected_ext = run([str(native_ext)]).stdout
        p = run([node, "-e", """
const fs = require('fs');
const b = fs.readFileSync(process.argv[1]);
if (!WebAssembly.validate(b)) { console.error('invalid ext module'); process.exit(1); }
const e = new WebAssembly.Instance(new WebAssembly.Module(b), {}).exports;
const got = e.read_counter() + ' ' + e.first() + '\\n';
if (got !== process.argv[2]) { console.error('ext mismatch: ' + got); process.exit(1); }
""", str(ext_mod), expected_ext])
        if p.returncode:
            raise SystemExit(p.stderr or p.stdout)

        # Function pointer across TUs: table-index and call_indirect type relocs.
        fp_objs = []
        for src in ("object_fp_main.c", "object_fp_op.c"):
            o = work / (src + ".o")
            p = run([str(aircc), "--target=wasm64-wasi", "-ffreestanding",
                     "--wasm-object", "-c", str(HERE / src), "-o", str(o)])
            if p.returncode:
                raise SystemExit("fp object emission failed:\n" + p.stderr)
            fp_objs.append(str(o))
        fp_mod = work / "fp.wasm"
        p = run([str(aircc), "--target=wasm64-wasi", "-ffreestanding",
                 "--wasm-object", *fp_objs, "-o", str(fp_mod)])
        if p.returncode:
            raise SystemExit("fp object link failed:\n" + p.stderr)
        native_fp = work / "native_fp"
        p = run([cc, str(HERE / "object_fp_main.c"), str(HERE / "object_fp_op.c"),
                 "-o", str(native_fp)])
        if p.returncode:
            raise SystemExit("native fp reference build failed:\n" + p.stderr)
        native_fp_exit = run([str(native_fp)]).returncode
        p = run([node, "-e", """
const fs = require('fs');
const { WASI } = require('node:wasi');
const wasi = new WASI({ version: 'preview1', args: [], env: {} });
const b = fs.readFileSync(process.argv[1]);
if (!WebAssembly.validate(b)) { console.error('invalid fp module'); process.exit(1); }
const i = new WebAssembly.Instance(new WebAssembly.Module(b), wasi.getImportObject());
const code = wasi.start(i);
if (code !== Number(process.argv[2])) { console.error('fp exit mismatch ' + code); process.exit(1); }
""", str(fp_mod), str(native_fp_exit)])
        if p.returncode:
            raise SystemExit(p.stderr or p.stdout)

        # Three TUs through an archive: data, table/call_indirect and direct
        # calls mixed across objects.
        ar = shutil.which("llvm-ar") or shutil.which("ar")
        if ar:
            three_objs = []
            for name in ("object_three_main.c", "object_three_ops.c",
                         "object_three_data.c"):
                o = work / (name + ".o")
                p = run([str(aircc), "--target=wasm64-wasi", "-ffreestanding",
                         "--wasm-object", "-c", str(HERE / name), "-o", str(o)])
                if p.returncode:
                    raise SystemExit("3-TU object emission failed:\n" + p.stderr)
                three_objs.append(o)
            archive = work / "libops.a"
            p = run([ar, "rcs", str(archive), str(three_objs[1]), str(three_objs[2])])
            if p.returncode:
                raise SystemExit("archive creation failed:\n" + p.stderr)
            three_mod = work / "three.wasm"
            p = run([str(aircc), "--target=wasm64-wasi", "-ffreestanding",
                     "--wasm-object", str(three_objs[0]), str(archive),
                     "-o", str(three_mod)])
            if p.returncode:
                raise SystemExit("3-TU archive link failed:\n" + p.stderr)
            native3 = work / "native3"
            p = run([cc, str(HERE / "object_three_main.c"),
                     str(HERE / "object_three_ops.c"),
                     str(HERE / "object_three_data.c"), "-o", str(native3)])
            if p.returncode:
                raise SystemExit("native 3-TU reference build failed:\n" + p.stderr)
            native3_exit = run([str(native3)]).returncode
            p = run([node, "-e", """
const fs = require('fs');
const { WASI } = require('node:wasi');
const wasi = new WASI({ version: 'preview1', args: [], env: {} });
const b = fs.readFileSync(process.argv[1]);
if (!WebAssembly.validate(b)) { console.error('invalid 3-TU module'); process.exit(1); }
const i = new WebAssembly.Instance(new WebAssembly.Module(b), wasi.getImportObject());
const code = wasi.start(i);
if (code !== Number(process.argv[2])) { console.error('3-TU exit mismatch ' + code); process.exit(1); }
""", str(three_mod), str(native3_exit)])
            if p.returncode:
                raise SystemExit(p.stderr or p.stdout)

        # i32/unsigned bodies keep valid local indices in object signatures.
        i32_obj = work / "i32.o"
        p = run([str(aircc), "--target=wasm64-wasi", "-ffreestanding",
                 "--wasm-object", "-c", str(HERE / "object_i32.c"), "-o", str(i32_obj)])
        if p.returncode:
            raise SystemExit("i32 object emission failed:\n" + p.stderr)
        i32_mod = work / "i32.wasm"
        p = run([str(aircc), "--target=wasm64-wasi", "-ffreestanding",
                 "--wasm-object", str(i32_obj), "-o", str(i32_mod)])
        if p.returncode:
            raise SystemExit("i32 object link failed:\n" + p.stderr)
        p = run([node, "-e", """
const fs = require('fs');
const { WASI } = require('node:wasi');
const wasi = new WASI({ version: 'preview1', args: [], env: {} });
const b = fs.readFileSync(process.argv[1]);
if (!WebAssembly.validate(b)) { console.error('invalid i32 module'); process.exit(1); }
const i = new WebAssembly.Instance(new WebAssembly.Module(b), wasi.getImportObject());
const code = wasi.start(i);
if (code !== 42) { console.error('i32 exit mismatch ' + code); process.exit(1); }
""", str(i32_mod)])
        if p.returncode:
            raise SystemExit(p.stderr or p.stdout)

        # WASI command: main in TU A, helper in TU B. Exit code is compared
        # with a native executable built from the same sources.
        w_obj = work / "wasi_main.o"
        p = run([str(aircc), "--target=wasm64-wasi", "-ffreestanding",
                 "--wasm-object", "-c", str(HERE / "object_wasi_main.c"), "-o", str(w_obj)])
        if p.returncode:
            raise SystemExit("object emission failed:\n" + p.stderr)
        wasi_mod = work / "wasi.wasm"
        p = run([str(aircc), "--target=wasm64-wasi", "-ffreestanding",
                 "--wasm-object", str(w_obj), str(b_obj), "-o", str(wasi_mod)])
        if p.returncode:
            raise SystemExit("two-TU WASI link failed:\n" + p.stderr)
        native_wasi = work / "native_wasi"
        p = run([cc, str(HERE / "object_wasi_main.c"), str(HERE / "object_tu_b.c"),
                 "-o", str(native_wasi)])
        if p.returncode:
            raise SystemExit("native WASI reference build failed:\n" + p.stderr)
        native_exit = run([str(native_wasi)]).returncode
        p = run([node, "-e", """
const fs = require('fs');
const { WASI } = require('node:wasi');
const wasi = new WASI({ version: 'preview1', args: [], env: {} });
const b = fs.readFileSync(process.argv[1]);
if (!WebAssembly.validate(b)) { console.error('invalid WASI module'); process.exit(1); }
const i = new WebAssembly.Instance(new WebAssembly.Module(b), wasi.getImportObject());
const code = wasi.start(i);
if (code !== Number(process.argv[2])) { console.error('exit mismatch ' + code); process.exit(1); }
""", str(wasi_mod), str(native_exit)])
        if p.returncode:
            raise SystemExit(p.stderr or p.stdout)

        # The same two-TU link on wasm32: memory32 objects through wasm-ld.
        w32_objs = []
        for src in ("object_tu_a.c", "object_tu_b.c"):
            o = work / (src + ".w32.o")
            p = run([str(aircc), "--target=wasm32-wasi", "-ffreestanding",
                     "--wasm-object", "-c", str(HERE / src), "-o", str(o)])
            if p.returncode:
                raise SystemExit("wasm32 object emission failed:\n" + p.stderr)
            w32_objs.append(str(o))
        w32_mod = work / "two32.wasm"
        p = run([str(aircc), "--target=wasm32-wasi", "-ffreestanding",
                 "--wasm-object", *w32_objs, "-o", str(w32_mod)])
        if p.returncode:
            raise SystemExit("two-TU wasm32 link failed:\n" + p.stderr)
        p = run([node, "-e", """
const fs = require('fs');
const b = fs.readFileSync(process.argv[1]);
if (!WebAssembly.validate(b)) { console.error('invalid wasm32 module'); process.exit(1); }
const e = new WebAssembly.Instance(new WebAssembly.Module(b), {}).exports;
if (e.entry(5n) !== 16n || e.helper(5n) !== 15n) { console.error('wasm32 wrong results'); process.exit(1); }
""", str(w32_mod)])
        if p.returncode:
            raise SystemExit(p.stderr or p.stdout)

        # Native reference: entry(5)=16, helper(7)=21.
        native_src = work / "native.c"
        native_src.write_text('''#include <stdio.h>
long entry(long); long helper(long);
int main(void) { printf("%ld %ld", entry(5), helper(7)); return 0; }
''')
        native = work / "native"
        p = run([cc, str(native_src), str(HERE / "object_tu_a.c"),
                 str(HERE / "object_tu_b.c"), "-o", str(native)])
        if p.returncode:
            raise SystemExit("native reference build failed:\n" + p.stderr)
        expected = run([str(native)]).stdout
        p = run([node, "-e", NODE_RUN, str(two), expected])
        if p.returncode:
            raise SystemExit(p.stderr or p.stdout)
    print("WASM_OBJECT_PASS: one-TU and two-TU (cross-TU call) wasm-ld roundtrips")
    return 0


if __name__ == "__main__":
    sys.exit(main())
