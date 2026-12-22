#!/usr/bin/env python3
"""Mutation + semantic-stress fuzzer for aircc/airc23-fe under ASan+UBSan."""

from __future__ import annotations

import argparse
import hashlib
import os
import pathlib
import random
import subprocess
import sys
import tempfile
import time

SEED_SNIPPETS = [
    b"""
    struct S { unsigned a:3; int b:17; unsigned :0; long c:33; };
    _Atomic(int) g = 1;
    int f(int n, ...) {
        __builtin_va_list ap;
        __builtin_va_start(ap, n);
        int a[n > 0 && n < 16 ? n : 1];
        switch (n) { case 0 ... 3: a[0] = n; break; default: a[0] = 1; }
        __builtin_va_end(ap);
        return a[0] + g;
    }
    """,
    b"""
    #pragma pack(push, 1)
    struct [[gnu::packed]] P { char c; _BitInt(65) b; union { double d; long l; } u; };
    #pragma pack(pop)
    constexpr int K = _Generic((1.0f), float: 1, double: 2, default: 3);
    typeof(K) main(void) {
        auto x = (struct P){ .c = 1, .u.d = 2.5 };
        return (int)x.c + K;
    }
    """,
    b"""
    #define CAT(a,b) a##b
    #define STR(x) #x
    #define M(x, ...) x + __VA_OPT__(1)
    _Static_assert(sizeof(long) == 8, "lp64");
    int foo(int x) {
        __label__ L1;
        if (x) goto L1;
        return 0;
    L1:
        return (int[]){1, 2, 3}[x & 1];
    }
    """,
    b"""
    typedef struct { double d; long l; } DL;
    DL ret_dl(double d, long l) {
        __asm__ volatile("" : "+r"(l) : "x"(d) : "memory");
        return (DL){d, l};
    }
    """,
]

SEMANTIC_EDGE_TEMPLATES = [
    # Incomplete / self-referential / zero-sized / huge bitfields & _BitInt
    lambda r: f"struct S {{ {r.choice(['int','_BitInt(65)','_Atomic int','_Bool','void'])} a : {r.choice([-1,0,1,33,64,65,129,999999])}; }}; int main(void){{ struct S s={{0}}; return s.a; }}\n".encode(),
    # _Generic / typeof / auto / constexpr edge cases
    lambda r: f"int main(void){{ int x=1; auto y = _Generic(({r.choice(['x','(void)0','(int[2]){1,2}','main'])}) , int: 1, int*: 2, default: {r.choice(['x','(void)0','\"a\"'])}); return (int)y; }}\n".encode(),
    # Preprocessor recursion / ## / # / __VA_OPT__ edge cases
    lambda r: f"#define F(a, ...) a ## __VA_ARGS__\n#define G(...) __VA_OPT__(__VA_ARGS__)\nint main(void){{ return F(1,{r.choice(['2','+3','/**/','','F(1,2)'])}) + G({r.choice(['0','','1,2'])}); }}\n".encode(),
    # Goto into VLA / switch case into VLA / nested loops
    lambda r: f"int f(int n){{ switch(n){{ case 0: {{ int a[n+1]; case 1: a[0]=3; return a[0]; }} default: return 0; }} }}\n".encode(),
    # Invalid / extreme array & compound literal & designated init
    lambda r: f"struct A {{ int x[3]; struct {{ int y, z; }} s; }}; int main(void){{ struct A a = {{ [{r.choice(['-1','0','99999999'])}] = 1, .s.y = 2, .{r.choice(['missing','s.z'])} = 3 }}; return a.s.y; }}\n".encode(),
    # Inline asm malformed constraints / clobbers
    lambda r: (
        'int f(int x){ __asm__ volatile("'
        + r.choice(["nop", "mov %0, %1", ""])
        + '" : "'
        + r.choice(["=r", "+m", "=X", "bad", ""])
        + '"(x) : "'
        + r.choice(["r", "i", "0", "99", ""])
        + '"(x) : "'
        + r.choice(["memory", "cc", "rax", "bogus", ""])
        + '"); return x; }\n'
    ).encode(),
    # Shift / div-by-zero / overflow in constant expressions & _Static_assert
    lambda r: f"_Static_assert(({r.choice(['1<<65','-1<<3','1/0','1%0','(1LL<<62)*4','0x7fffffff+1'])}) == 0, \"ok\");\n".encode(),
    # Deeply nested expressions / types that reach CIR & AIR lowering
    lambda r: (
        "typedef " + r.choice(["int", "double", "_BitInt(65)", "__int128", "struct { long a; double b; }"]) + " T;\n"
        "T f(T a, T b) { return " + "(".join(["a"] * r.randint(1, 20)) + ") " * 0 + "; }\n"
    ).encode(),
    # Valid-ish tricky C reaching CIR/AIR with random ops & casts
    lambda r: (
        f"struct [[gnu::packed]] P {{ unsigned a:{r.randint(1,31)}; signed b:{r.randint(1,31)}; _BitInt({r.choice([9,33,65,127])}) c; }};\n"
        f"struct P go(struct P x, int k) {{\n"
        f"  x.a += k; x.b ^= (k << {r.choice([0,1,31,32,63])});\n"
        f"  x.c = (x.c {r.choice(['+','-','*','/','%','^','<<','>>'])} (k ? k : 1));\n"
        f"  return x;\n}}\n"
    ).encode(),
]

TOKENS = [
    b"struct", b"union", b"enum", b"typedef", b"static", b"inline", b"_Atomic",
    b"_BitInt(", b"__int128", b"__attribute__((packed))", b"[[gnu::packed]]",
    b"_Alignas(", b"sizeof(", b"_Alignof(", b"typeof(", b"_Generic(", b"constexpr",
    b"auto", b"switch", b"case", b"default:", b"goto", b"continue;", b"break;",
    b"return", b"va_arg(ap, int)", b"__builtin_object_size(", b"#pragma pack(",
    b"#define ", b"#if ", b"#endif", b"##", b"__VA_ARGS__", b"__VA_OPT__(",
    b":", b";", b"{", b"}", b"(", b")", b"[", b"]", b"*", b"&", b"->", b".",
    b"0", b"-1", b"64", b"65", b"128", b"999999999999999", b"...", b"?",
]


def mutate(data: bytes, rng: random.Random) -> bytes:
    if rng.random() < 0.45:
        return rng.choice(SEMANTIC_EDGE_TEMPLATES)(rng)
    buf = bytearray(data)
    ops = rng.randint(1, 5)
    for _ in range(ops):
        kind = rng.randrange(8)
        if kind == 0 and buf:
            i = rng.randrange(len(buf))
            buf[i] ^= rng.randint(1, 255)
        elif kind == 1 and len(buf) > 4:
            a = rng.randrange(len(buf) - 1)
            b = min(len(buf), a + rng.randint(1, max(2, len(buf) // 4)))
            del buf[a:b]
        elif kind == 2:
            tok = rng.choice(TOKENS)
            pos = rng.randrange(len(buf) + 1)
            buf[pos:pos] = tok + b" "
        elif kind == 3 and len(buf) > 2:
            a = rng.randrange(len(buf))
            b = min(len(buf), a + rng.randint(1, 32))
            pos = rng.randrange(len(buf) + 1)
            buf[pos:pos] = buf[a:b]
        elif kind == 4:
            ch_open, ch_close = rng.choice([(b"(", b")"), (b"{", b"}"), (b"[", b"]"), (b"*", b"")])
            depth = rng.randint(16, 128)
            pos = rng.randrange(len(buf) + 1)
            buf[pos:pos] = ch_open * depth + b"int x" + ch_close * depth
        elif kind == 5:
            pos = rng.randrange(len(buf) + 1)
            weird = rng.choice([
                b"\n#pragma pack(push, 999999999999)\n",
                b"\n#define A A A\nA\n",
                b"\n_BitInt(0) x;\n",
                b"\n_BitInt(9999999) x;\n",
                b"\nstruct S { int x : -1; int y : 999999; };\n",
                b"\n\"unterminated\\",
                b"\n/* unterminated comment",
                b"\x00\xff\xfe",
            ])
            buf[pos:pos] = weird
        elif kind == 6 and len(buf) > 8:
            del buf[rng.randrange(1, len(buf)):]
        else:
            other = rng.choice(SEED_SNIPPETS)
            pos = rng.randrange(len(buf) + 1)
            a = rng.randrange(len(other))
            buf[pos:pos] = other[a:a + rng.randint(1, len(other) - a)]
    return bytes(buf[:16384])


def is_crash(rc: int, stderr: str) -> str | None:
    if rc < 0 or rc >= 128:
        return f"signal/rc={rc}"
    markers = (
        "AddressSanitizer",
        "UndefinedBehaviorSanitizer",
        "runtime error:",
        "Sanitizer:",
        "Assertion",
        "SIGSEGV",
        "Segmentation fault",
    )
    for m in markers:
        if m in stderr:
            return m
    return None


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cc", required=True, help="path to ASan+UBSan aircc")
    parser.add_argument("--seconds", type=float, default=30.0)
    parser.add_argument("--seed", type=lambda x: int(x, 0), default=0xF022A12C)
    parser.add_argument("--save-crashes", type=pathlib.Path, default=None)
    args = parser.parse_args()

    cc = pathlib.Path(args.cc).resolve()
    fe = cc.parent / "airc23-fe"
    inc = cc.parent / "air-c23-include"
    use_fe = fe.exists() and inc.exists()
    repo_root = pathlib.Path(__file__).resolve().parents[2]
    corpus = list(SEED_SNIPPETS)
    for p in sorted((repo_root / "tests" / "c23" / "abi").glob("*.c"))[:4]:
        corpus.append(p.read_bytes()[:4096])

    rng = random.Random(args.seed)
    env = os.environ.copy()
    env["ASAN_OPTIONS"] = "detect_leaks=0:abort_on_error=1:symbolize=1"
    env["UBSAN_OPTIONS"] = "print_stacktrace=1:halt_on_error=1"

    runs = 0
    crashes: dict[str, tuple[str, bytes, str]] = {}
    start = time.monotonic()

    with tempfile.TemporaryDirectory(prefix="aircc-fuzz-") as td:
        root = pathlib.Path(td)
        src = root / "fuzz.c"
        asm_out = root / "fuzz.s"

        while time.monotonic() - start < args.seconds:
            base = rng.choice(corpus)
            mutated = mutate(base, rng)
            src.write_bytes(mutated)

            mode = rng.choice(["-fsyntax-only", "-S"])
            opt = rng.choice(["-O0", "-O2"])
            if use_fe and rng.random() < 0.85:
                argv = [str(fe), "-std=c23", "-isystem", str(inc), opt, mode]
                if mode == "-S":
                    argv += ["-o", str(asm_out)]
                argv.append(str(src))
            else:
                argv = [str(cc), "-std=c23", opt, mode, str(src)]
                if mode == "-S":
                    argv += ["-o", str(asm_out)]

            try:
                p = subprocess.run(argv, cwd=root, env=env, capture_output=True, timeout=5)
                err = p.stderr.decode(errors="replace")
                hit = is_crash(p.returncode, err)
            except subprocess.TimeoutExpired:
                hit = "timeout>5s"
                err = "timeout"

            runs += 1
            if hit:
                sig_line = next(
                    (ln for ln in err.splitlines() if "runtime error:" in ln or "ERROR:" in ln or "#" in ln),
                    hit,
                )
                sig_key = hashlib.sha1((hit + "|" + sig_line[:120]).encode()).hexdigest()[:12]
                if sig_key not in crashes:
                    crashes[sig_key] = (f"{hit} ({mode} {opt}): {sig_line}", mutated, err)
                    if args.save_crashes:
                        cdir = args.save_crashes / sig_key
                        cdir.mkdir(parents=True, exist_ok=True)
                        (cdir / "repro.c").write_bytes(mutated)
                        (cdir / "stderr.txt").write_text(err, encoding="utf-8")
                        (cdir / "cmd.txt").write_text(" ".join(argv) + "\n", encoding="utf-8")

    elapsed = time.monotonic() - start
    print(f"Fuzzed {runs} iterations in {elapsed:.1f}s: {len(crashes)} unique crash/UB signatures", flush=True)
    for k, (desc, _, _) in crashes.items():
        print(f"  [{k}] {desc}", flush=True)
    return 1 if crashes else 0


if __name__ == "__main__":
    sys.exit(main())
