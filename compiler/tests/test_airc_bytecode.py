"""End-to-end smoke test for airc emit-bc, check-bc, and run-bc."""
import ctypes
import mmap
from pathlib import Path
import platform
import random
import struct
import subprocess as sp
import sys
import tempfile

airc = Path(sys.argv[1]).resolve()
examples = Path(sys.argv[2]).resolve()


def run(*cmd, expect_rc=0, expect_err=None):
    p = sp.run(cmd, check=False, capture_output=True, text=True, timeout=30)
    if p.returncode != expect_rc:
        raise AssertionError((cmd, expect_rc, p.returncode, p.stdout, p.stderr))
    if expect_err is not None and expect_err not in p.stderr:
        raise AssertionError((cmd, expect_err, p.stderr))
    return p.stdout, p.stderr


def header_features(path):
    data = path.read_bytes()
    assert data[:8] == b"AIRBC\r\n\x1a", data[:8]
    return struct.unpack_from("<HHHH", data, 8)


def read_value(*cmd):
    out, _ = run(*cmd)
    return int(out.strip())


def native_function(image):
    if (sys.platform != "linux" or platform.machine() != "x86_64" or
            ctypes.sizeof(ctypes.c_void_p) != 8):
        return None, None
    page = mmap.mmap(-1, len(image), prot=mmap.PROT_READ | mmap.PROT_WRITE)
    page[:] = image
    address = ctypes.addressof(ctypes.c_char.from_buffer(page))
    protect = ctypes.CDLL(None, use_errno=True).mprotect
    protect.argtypes = (ctypes.c_void_p, ctypes.c_size_t, ctypes.c_int)
    if protect(address, len(image), mmap.PROT_READ | mmap.PROT_EXEC) != 0:
        page.close()
        print("Native execution unavailable: test mapping could not be made executable",
              file=sys.stderr)
        return None, None
    f = ctypes.CFUNCTYPE(ctypes.c_uint64, ctypes.c_uint64, ctypes.c_uint64)(address)
    return page, f


def test_signed_division(work):
    minimum, maximum = -(1 << 63), (1 << 63) - 1
    mask = (1 << 64) - 1
    cases = [(a, b) for a in (minimum, -61, -2, 0, 2, 61, maximum)
             for b in (minimum, -13, -1, 1, 13, maximum)]
    rng = random.Random(1729)
    cases += [(rng.randint(minimum, maximum), rng.choice((-1, 1)) * rng.randint(1, 1 << 32))
              for _ in range(24)]
    for opcode in ("div", "rem"):
        typed_air = work / f"{opcode}.air"
        typed_air.write_text(
            "fn signed i64 i64 %a i64 %b\n"
            "  .reg .s64 %r;\n"
            f"  {opcode}.s64 %r, %a, %b;\n"
            "  ret %r;\n")
        bytecode = work / f"{opcode}.bc"
        native = work / f"{opcode}.bin"
        run(str(airc), "emit-bc", str(typed_air), str(bytecode))
        assert header_features(bytecode) == (1, 0, 1, 2)
        run(str(airc), "check-bc", str(bytecode))
        run(str(airc), "emit", "x64-sysv", str(typed_air), str(native))
        page, fn = native_function(native.read_bytes())
        try:
            for a, b in cases:
                # Python // rounds down, so divide magnitudes then apply sign.
                q = abs(a) // abs(b)
                if (a < 0) != (b < 0):
                    q = -q
                expected = (q if opcode == "div" else a - q * b) & mask
                got = read_value(str(airc), "run-bc", str(bytecode),
                                 hex(a & mask), hex(b & mask))
                assert got == expected, (opcode, a, b, expected, got)
                # The VM defines this overflow case; x86 idiv would trap.
                if fn is not None and (a, b) != (minimum, -1):
                    assert got == fn(a & mask, b & mask), (opcode, a, b, got)
        finally:
            del fn
            if page is not None:
                page.close()
        for cli, flags in (("run-bc", ("--allow-host-jit",)),
                           ("vm-run", ("--interpret",))):
            assert read_value(str(airc), cli, *flags, str(bytecode), hex(minimum & mask), "-1") == (
                minimum & mask if opcode == "div" else 0)
            run(str(airc), cli, *flags, str(bytecode), "-8", "0",
                expect_rc=1, expect_err="div-by-zero")

        # Even two known feature bits cannot conceal a missing or unused bit.
        bad = work / "bad-feature.bc"
        for bits, message in [(0, "sdiv feature"), (1, "sdiv feature"),
                              (3, "unused required feature"), (6, "unknown profile")]:
            data = bytearray(bytecode.read_bytes())
            data[14] = bits
            bad.write_bytes(data)
            run(str(airc), "check-bc", str(bad), expect_rc=1, expect_err=message)

    memory_source = work / "signed-memory.air"
    memory_source.write_text(
        "fn signed_mem u64 u64 %off i64 %a i64 %b u64 %x u64 %y\n"
        "  .reg .s64 %r;\n"
        "  .reg .u64 %u, %v;\n"
        "  rem.s64 %r, %a, %b;\n"
        "  div.u64 %u, %x, %y;\n"
        "  st.s64 %off, %r;\n"
        "  ld.u64 %v, %off;\n"
        "  xor.u64 %u, %u, %v;\n"
        "  ret %u;\n")
    memory = work / "signed-memory.bc"
    run(str(airc), "emit-bc", str(memory_source), str(memory),
        expect_rc=1, expect_err="outside requested AIRBC profile")
    assert not memory.exists()
    run(str(airc), "emit-bc", "--guest-bytes", "64", str(memory_source), str(memory))
    assert header_features(memory) == (1, 1, 2, 3)
    run(str(airc), "check-bc", str(memory))
    for offset in ("0", "7", "56"):
        got = read_value(str(airc), "run-bc", str(memory), offset, "-100", "9", "20", "9")
        assert got == (mask ^ 2)
    run(str(airc), "run-bc", str(memory), "57", "-100", "9", "20", "9",
        expect_rc=1, expect_err="memory-bounds")


def main():
    with tempfile.TemporaryDirectory(prefix="airc-bc-") as tmp:
        work = Path(tmp)

        # 1. sum.air (no udiv/umod): required_features must stay 0.
        sum_air = examples / "sum.air"
        sum_bc = work / "sum.bc"
        run(str(airc), "emit-bc", str(sum_air), str(sum_bc))
        assert header_features(sum_bc) == (1, 0, 1, 0)
        run(str(airc), "check-bc", str(sum_bc))
        out, _ = run(str(airc), "run-bc", str(sum_bc), "10")
        assert out.strip() == "55", out
        out, _ = run(str(airc), "run-bc", "--allow-host-jit", str(sum_bc), "10")
        assert out.strip() == "55", out
        run(str(airc), "run-bc", "--fuel", "10", str(sum_bc), "100",
            expect_rc=1, expect_err="fuel-exhausted")

        # Negative CLI check: emit-bc refuses to overwrite an existing file.
        run(str(airc), "emit-bc", str(sum_air), str(sum_bc),
            expect_rc=1, expect_err="cannot write")

        # 2. gcd_u64.air (uses rem.u64): required_features bit 0 must be set,
        #    and the same AIR 3 source compiles natively to x64-sysv.
        gcd_air = examples / "gcd_u64.air"
        gcd_bc = work / "gcd.bc"
        gcd_bin = work / "gcd.x64.bin"
        run(str(airc), "emit-bc", str(gcd_air), str(gcd_bc))
        assert header_features(gcd_bc) == (1, 0, 1, 1)
        run(str(airc), "check-bc", str(gcd_bc))
        run(str(airc), "emit", "x64-sysv", str(gcd_air), str(gcd_bin))
        assert gcd_bin.stat().st_size > 0
        for a, b, expected in [
            ("48", "18", "6"),
            ("0", "7", "7"),
            ("17", "0", "17"),
            ("0xffffffffffffffff", "0x8000000000000000", "1"),
            ("0xffffffffffffffff", "0x00000000ffffffff", "4294967295"),
        ]:
            out, _ = run(str(airc), "run-bc", str(gcd_bc), a, b)
            assert out.strip() == expected, (a, b, expected, out)
            out, _ = run(str(airc), "run-bc", "--allow-host-jit", str(gcd_bc), a, b)
            assert out.strip() == expected, (a, b, expected, out)

        # 3. Direct div.u64 / rem.u64 + divisor-0 safety (no SIGFPE).
        qmix_air = work / "qmix.air"
        qmix_air.write_text(
            "fn qmix u64 u64 %a u64 %b\n"
            "  .reg .u64 %q, %r;\n"
            "  div.u64 %q, %a, %b;\n"
            "  rem.u64 %r, %a, %b;\n"
            "  xor.u64 %q, %q, %r;\n"
            "  ret %q;\n"
        )
        qmix_bc = work / "qmix.bc"
        run(str(airc), "emit-bc", str(qmix_air), str(qmix_bc))
        assert header_features(qmix_bc) == (1, 0, 1, 1)
        expected_qmix = str(((1 << 64) - 1) // 3 ^ (((1 << 64) - 1) % 3))
        out, _ = run(str(airc), "run-bc", str(qmix_bc), "0xffffffffffffffff", "3")
        assert out.strip() == expected_qmix, out
        run(str(airc), "run-bc", str(qmix_bc), "10", "0",
            expect_rc=1, expect_err="div-by-zero")
        run(str(airc), "run-bc", "--allow-host-jit", str(qmix_bc), "10", "0",
            expect_rc=1, expect_err="div-by-zero")

        # 4. Profile 2 private guest memory + rem.u64 via --guest-bytes.
        mem_air = work / "mem_rem.air"
        mem_air.write_text(
            "fn mem_rem u64 u64 %off u64 %val u64 %div\n"
            "  .reg .u64 %r, %loaded;\n"
            "  rem.u64 %r, %val, %div;\n"
            "  st.u64 %off, %r;\n"
            "  ld.u64 %loaded, %off;\n"
            "  ret %loaded;\n"
        )
        mem_bc = work / "mem_rem.bc"
        run(str(airc), "emit-bc", "--guest-bytes", "64", str(mem_air), str(mem_bc))
        assert header_features(mem_bc) == (1, 1, 2, 1)
        run(str(airc), "check-bc", str(mem_bc))
        out, _ = run(str(airc), "run-bc", str(mem_bc), "8", "100", "7")
        assert out.strip() == "2", out
        run(str(airc), "run-bc", str(mem_bc), "60", "100", "7",
            expect_rc=1, expect_err="memory-bounds")
        run(str(airc), "run-bc", str(mem_bc), "0", "100", "0",
            expect_rc=1, expect_err="div-by-zero")

        # 5. Negative check-bc and volatile rejection.
        corrupt = bytearray(sum_bc.read_bytes())
        corrupt[14] = 4  # unknown feature bit
        bad_bc = work / "bad.bc"
        bad_bc.write_bytes(corrupt)
        run(str(airc), "check-bc", str(bad_bc), expect_rc=1, expect_err="offset 12")
        trunc_bc = work / "trunc.bc"
        trunc_bc.write_bytes(sum_bc.read_bytes()[:20])
        run(str(airc), "check-bc", str(trunc_bc), expect_rc=1, expect_err="offset 0")

        vol_air = examples / "volatile_guarded.air"
        vol_bc = work / "vol.bc"
        run(str(airc), "emit-bc", str(vol_air), str(vol_bc), expect_rc=1)
        assert not vol_bc.exists()

        # Single-function binaries reject bundle-only flags.
        run(str(airc), "run-bc", "--entry", "0", str(sum_bc), "1",
            expect_rc=2, expect_err="AIRBC 1.2 bundle")

        # 6. Profile 3 (AIRBC 1.2) bundle with udiv/umod via check-bc/run-bc.
        #    fn 0: entry(u64, u64) -> call fn 1
        #    fn 1: callee(u64 a, u64 b) -> (a / b) ^ (a % b)
        def blk(count, exit_tag, result=0, target=0):
            return struct.pack("<IBII", count, exit_tag, result, target)

        def inst(op, ty, a=0, b=0, c=0, aux=0, imm=0):
            return struct.pack("<HBIIIIQ", op, ty, a, b, c, aux, imm)

        def arithmetic_bundle(t, features, div_tag, rem_tag):
            return (b"AIRBC\r\n\x1a" + struct.pack("<HHHHHH", 1, 2, 3, features, 2, 0)
                    + struct.pack("<BBHIIIII", 2, t, 0, 3, 1, 0, 1, 2)
                    + bytes([t, t]) + blk(3, 2, result=2)
                    + inst(2, t) + inst(2, t, imm=1) + inst(23, t)
                    + struct.pack("<HHIII", 1, 2, 0, 0, 1)
                    + struct.pack("<BBHIIIII", 2, t, 0, 5, 1, 0, 0, 0)
                    + bytes([t, t]) + blk(5, 2, result=4)
                    + inst(2, t) + inst(2, t, imm=1)
                    + inst(div_tag, t, a=0, b=1) + inst(rem_tag, t, a=0, b=1)
                    + inst(17, t, a=2, b=3))

        bundle_bc = work / "bundle.bc"
        bundle_bc.write_bytes(arithmetic_bundle(2, 1, 25, 26))
        run(str(airc), "check-bc", str(bundle_bc))
        out, _ = run(str(airc), "run-bc", "--entry", "0", "--max-depth", "2",
                     str(bundle_bc), "100", "7")
        assert out.strip() == str((100 // 7) ^ (100 % 7)), out
        run(str(airc), "run-bc", "--entry", "0", "--max-depth", "2",
            str(bundle_bc), "100", "0", expect_rc=1, expect_err="div-by-zero")
        run(str(airc), "run-bc", "--allow-host-jit", str(bundle_bc), "100", "7",
            expect_rc=2, expect_err="not supported for AIRBC 1.2 bundles")

        test_signed_division(work)

        # Profile 3 is produced by air_bytecode_bundle_encode (covered by the
        # C fixture), not emit-bc. This independent wire image exercises both
        # CLI engines and fixes the exact tags on the decoder side.
        signed = arithmetic_bundle(1, 2, 27, 28)
        signed_bundle = work / "signed-bundle.bc"
        signed_bundle.write_bytes(signed)
        run(str(airc), "check-bc", str(signed_bundle))
        for arguments in [("-17", "5", 3), ("0x8000000000000000", "-1", 1 << 63)]:
            a, b, expected = arguments
            for cli, flags in (("run-bc", ("--entry", "0", "--max-depth", "2")),
                               ("vm-run", ("--interpret", "--entry", "0"))):
                assert read_value(str(airc), cli, *flags, str(signed_bundle), a, b) == expected
                run(str(airc), cli, *flags, str(signed_bundle), a, "0",
                    expect_rc=1, expect_err="div-by-zero")
        missing = bytearray(signed)
        missing[14] = 0
        signed_bundle.write_bytes(missing)
        run(str(airc), "check-bc", str(signed_bundle), expect_rc=1, expect_err="sdiv feature")


if __name__ == "__main__":
    main()
