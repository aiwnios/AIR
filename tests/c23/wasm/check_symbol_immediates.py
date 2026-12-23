#!/usr/bin/env python3
"""A numeric i64 immediate must never be read as a Wasm table identity.

Regression for `unsigned long long numeric_high(void){return
0x800000000000002aULL;}` compiled with
`aircc --target=wasm32-wasi --wasm-object -ffreestanding -O2 -c`:
the emitter used to treat any immediate >= AIR_WASM_TABLE_ADDR_BASE as
"base + symbol id", so the object carried a table-index relocation to an
illegal symbol and llvm-readobj/wasm-ld rejected it.

The test parses the Wasm object directly, so it does not depend on a Wasm
disassembler: numeric immediates (including the old base itself and
base+1, which aliases a *valid* symbol) must produce no table relocation,
while a real function address must still produce valid ones.
"""
import json
import shutil
import subprocess as sp
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent

# Wasm relocation types that name a function-table entry.
TABLE_RELOC_TYPES = {1, 2, 12, 18, 19, 24}
# Relocation types whose record carries a trailing addend.
ADDEND_TYPES = {3, 4, 5, 8, 9, 11, 14, 15, 16, 17, 21, 23, 25}

NUMERIC_WANT = {
    "numeric_high": 0x800000000000002A,
    "numeric_control": 0x400000000000002A,
    "numeric_base": 0x7FFF000000000000,
    "numeric_base_1": 0x7FFF000000000001,
    "numeric_base_42": 0x7FFF00000000002A,
    "numeric_sign": 0x8000000000000000,
    "numeric_all": 0xFFFFFFFFFFFFFFFF,
    "numeric_max": 0x7FFFFFFFFFFFFFFF,
    "numeric_hi32": 0xFFFFFFFF00000000,
}


def uleb(data, off):
    result = shift = 0
    while True:
        byte = data[off]
        off += 1
        result |= (byte & 0x7F) << shift
        if not byte & 0x80:
            return result, off
        shift += 7


def sleb(data, off):
    result = shift = 0
    while True:
        byte = data[off]
        off += 1
        result |= (byte & 0x7F) << shift
        shift += 7
        if not byte & 0x80:
            if byte & 0x40:
                result -= 1 << shift
            return result, off


def parse_object(path):
    """Return (symbol count, [(reloc type, offset, index)])."""
    data = path.read_bytes()
    if data[:8] != b"\0asm\x01\0\0\0":
        raise SystemExit(f"{path}: not a Wasm object")
    off = 8
    symbols = None
    relocs = []
    while off < len(data):
        section = data[off]
        off += 1
        size, off = uleb(data, off)
        end = off + size
        if section == 0:  # custom
            namelen, p = uleb(data, off)
            name = data[p:p + namelen].decode("utf-8", "replace")
            p += namelen
            if name == "linking":
                version, p = uleb(data, p)
                if version != 2:
                    raise SystemExit(f"{path}: unsupported linking version")
                while p < end:
                    sub = data[p]
                    p += 1
                    sub_size, p = uleb(data, p)
                    sub_end = p + sub_size
                    if sub == 8:  # WASM_SYMBOL_TABLE
                        symbols, p = uleb(data, p)
                    p = sub_end
            elif name.startswith("reloc."):
                _, p = uleb(data, p)  # target section index
                count, p = uleb(data, p)
                for _ in range(count):
                    kind, p = uleb(data, p)
                    offset, p = uleb(data, p)
                    index, p = uleb(data, p)
                    if kind in ADDEND_TYPES:
                        _, p = sleb(data, p)
                    relocs.append((kind, offset, index))
                if p != end:
                    raise SystemExit(f"{path}: malformed {name} section")
        off = end
    if symbols is None:
        raise SystemExit(f"{path}: no linking symbol table")
    return symbols, relocs


def run(cmd, **kw):
    return sp.run([str(c) for c in cmd], capture_output=True, text=True,
                  timeout=180, **kw)


def compile_object(aircc, source, output, target="wasm32-wasi"):
    p = run([aircc, f"--target={target}", "--wasm-object", "-ffreestanding",
             "-O2", "-c", source, "-o", output])
    if p.returncode:
        raise SystemExit(f"object emission failed ({target}):\n{p.stderr}")


def check_readobj(obj):
    readobj = shutil.which("llvm-readobj")
    if not readobj:
        return False
    p = run([readobj, "--relocations", "--symbols", obj])
    if p.returncode:
        raise SystemExit(f"llvm-readobj rejected {obj}:\n{p.stdout}\n{p.stderr}")
    return True


def check_indices(obj, symbols, relocs):
    for kind, offset, index in relocs:
        if index >= symbols:
            raise SystemExit(
                f"{obj}: relocation type {kind} at {offset} names symbol "
                f"{index}, symbol table has {symbols}")


def link(wasm_ld, obj, output, wasm64=False):
    cmd = [wasm_ld]
    if wasm64:
        cmd.append("-mwasm64")
    cmd += ["--no-entry", "--export-all", obj, "-o", output]
    p = run(cmd)
    if p.returncode:
        raise SystemExit(f"wasm-ld rejected {obj}:\n{p.stderr}")


def check_numeric(aircc, work):
    obj = work / "symbol_immediates.o"
    compile_object(aircc, HERE / "symbol_immediates.c", obj)
    symbols, relocs = parse_object(obj)
    table = [r for r in relocs if r[0] in TABLE_RELOC_TYPES]
    if table:
        raise SystemExit(f"numeric immediates produced table relocations: {table}")
    check_indices(obj, symbols, relocs)
    check_readobj(obj)
    wasm_ld = shutil.which("wasm-ld")
    node = shutil.which("node")
    if not wasm_ld or not node:
        print("note: wasm-ld/node unavailable, numeric runtime check skipped")
        return
    linked = work / "symbol_immediates.wasm"
    link(wasm_ld, obj, linked)
    script = """
const fs = require('fs');
const e = new WebAssembly.Instance(new WebAssembly.Module(fs.readFileSync(process.argv[1])), {}).exports;
const want = JSON.parse(process.argv[2]);
const u = x => BigInt.asUintN(64, x).toString(16);
for (const k of Object.keys(want)) {
  const got = u(e[k]());
  if (got !== want[k]) { console.error(k + ': got 0x' + got + ', want 0x' + want[k]); process.exit(1); }
}
"""
    expected = {name: format(value, "x") for name, value in NUMERIC_WANT.items()}
    p = run([node, "-e", script, linked, json.dumps(expected)])
    if p.returncode:
        raise SystemExit(f"numeric values mismatch:\n{p.stderr or p.stdout}")


def check_table_address(aircc, work):
    for target, suffix in (("wasm32-wasi", "32"), ("wasm64-wasi", "64")):
        obj = work / f"table_address{suffix}.o"
        compile_object(aircc, HERE / "table_address.c", obj, target)
        symbols, relocs = parse_object(obj)
        table = [r for r in relocs if r[0] in TABLE_RELOC_TYPES]
        if not table:
            raise SystemExit(f"real function address lost its table relocation ({target})")
        check_indices(obj, symbols, relocs)
        check_readobj(obj)
        wasm_ld = shutil.which("wasm-ld")
        if not wasm_ld:
            print("note: wasm-ld unavailable, table link check skipped")
            return
        linked = work / f"table_address{suffix}.wasm"
        link(wasm_ld, obj, linked, wasm64=suffix == "64")
        if suffix != "64":
            continue
        node = shutil.which("node")
        if not node:
            print("note: node unavailable, table runtime check skipped")
            continue
        script = """
const fs = require('fs');
const e = new WebAssembly.Instance(new WebAssembly.Module(fs.readFileSync(process.argv[1])), {}).exports;
if (!(e.addr_f() > 0n)) { console.error('function address is not a table index'); process.exit(1); }
if (e.call_ptr() !== 1n) { console.error('indirect call through a local pointer failed'); process.exit(1); }
if (e.pick(1n) !== 1n || e.pick(0n) !== 2n) { console.error('selecting between function addresses failed'); process.exit(1); }
"""
        p = run([node, "-e", script, linked])
        if p.returncode:
            raise SystemExit(f"table address runtime check failed:\n{p.stderr or p.stdout}")


def main():
    if len(sys.argv) < 2:
        raise SystemExit("usage: check_symbol_immediates.py <aircc> [cc]")
    aircc = Path(sys.argv[1]).resolve()
    with tempfile.TemporaryDirectory(prefix="air-wasm-symimm-") as tmp:
        work = Path(tmp)
        check_numeric(aircc, work)
        check_table_address(aircc, work)
    return 0


if __name__ == "__main__":
    sys.exit(main())
