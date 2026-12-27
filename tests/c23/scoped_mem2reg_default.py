import re
import subprocess
import sys
import tempfile
from pathlib import Path

cc = Path(sys.argv[1]).resolve()
enable = "--air-c-scoped-mem2reg"
disable = "--no-air-c-scoped-mem2reg"

with tempfile.TemporaryDirectory() as temp:
    root = Path(temp)
    source = root / "scoped.c"
    asm = root / "scoped.s"
    source.write_text("""
extern unsigned touch(unsigned);
unsigned scoped(unsigned sel, unsigned a, volatile unsigned *v) {
    unsigned x;
    switch (sel % 12) {
    case 0: case 2: x = a + 21; break;
    case 4 ... 6: x = a * 17; break;
    case 7: x = a ^ 90; break;
    default: x = a + 1; break;
    }
    unsigned before = *v;
    unsigned result = touch(x);
    return before + result + *v;
}
""")

    def build(*flags, compiler=cc):
        mode = ("-S",) if compiler == cc else (
            "--emit-air-asm", "--optimize-switches", "--forward-local-stores")
        subprocess.run([compiler, *flags, "-fverbose-asm", *mode, source,
                        "-o", asm], check=True)
        return asm.read_text()

    def promoted(text):
        marker = re.search(r"AIR scoped C mem2reg scoped: locals=(\d+)", text)
        return int(marker[1]) if marker else 0

    for compiler in (cc, cc.with_name("airc23-fe")):
        for tier in ("-O2", "-O3"):
            default = build(tier, compiler=compiler)
            off = build(tier, disable, compiler=compiler)
            assert promoted(default) > 0, (compiler, tier)
            assert default == build(tier, disable, enable, compiler=compiler)
            assert off == build(tier, enable, disable, compiler=compiler)
            assert not promoted(off)
            legacy = build(tier, "--air-c-mem2reg", compiler=compiler)
            assert not promoted(legacy)
            assert legacy == build(tier, "--air-c-mem2reg", disable, compiler=compiler)
            assert promoted(build(tier, "--air-c-mem2reg", enable, compiler=compiler))
        # -O/-O1 use the inexpensive scoped planner by default. Check
        # effective promotion and last-tier/last-switch behavior, not
        # just output equality for a silently disabled pass.
        for tier in ("-O", "-O1"):
            default = build(tier, compiler=compiler)
            assert promoted(default) > 0, (compiler, tier)
            assert default == build("-O2", tier, disable, enable, compiler=compiler)
            assert not promoted(build(tier, enable, disable, compiler=compiler))
        for tier in ("-O0", "-Og", "-Os", "-Oz"):
            assert build(tier, compiler=compiler) == build(tier, enable, compiler=compiler)
            assert not promoted(build("-O2", tier, compiler=compiler))

    # Keep a private cursor live across an indirect callback. An escaped
    # cursor, a volatile cursor, and a cursor first written outside entry
    # must each stay on the conservative path.
    cases = "\n".join(f"case {n}: sum += {n}; break;" for n in range(1, 18))
    source.write_text("""
static void bump(unsigned *p) { *p += 1; }
static __attribute__((noinline)) void skip(unsigned **p) { ++*p; }
unsigned scoped(unsigned *start, void (*visit)(unsigned *)) {
    unsigned *cursor = start;
    unsigned *escaped = start;
    unsigned *volatile observable = start;
    unsigned *late;
    unsigned sum = 0;
    if (!start) return 0;
    late = start;
    skip(&escaped);
    for (;;) {
        switch (*cursor) {
        case 0: return sum + *escaped + *observable + *late;
        case 18: visit(cursor + 1); break;
        """ + cases + """
        default: return 999;
        }
        ++cursor;
    }
}
int main(void) {
    unsigned input[] = {18, 4, 17, 0};
    return scoped(input, bump) != 63 || input[1] != 5;
}
""")
    # cursor is promoted by scoped C mem2reg; read-only scalar parameters
    # (start, cb) are already bound directly as CIR_PARAM at CIR creation time.
    # Also verify the explicit --no-air-direct-scalar opt-out restores all 3.
    for tier in ("-O2", "-O3"):
        text = build(tier)
        assert promoted(text) >= 1, text
        assert not promoted(build(tier, disable))
        for flags in ([], [disable]):
            exe = root / "dispatch"
            subprocess.run([cc, tier, *flags, source, "-o", exe], check=True)
            subprocess.run([exe], check=True)

    # No switch dispatch. Only the private accumulator may be carried
    # through the call. Reload both the captured slot and the pointee.
    source.write_text("""
static unsigned *saved;
static void bump(unsigned *p) { *saved += 2; *p += 3; }
unsigned scoped(unsigned *p, void (*visit)(unsigned *), unsigned n) {
    unsigned sum = 0, escaped = 1;
    saved = &escaped;
    for (unsigned i = 0; i < n; ++i) {
        visit(p);
        sum += escaped + *p;
    }
    return sum;
}
int main(void) {
    unsigned x = 0;
    return scoped(&x, bump, 3) != 33 || x != 9;
}
""")
    for tier in ("-O2", "-O3"):
        assert promoted(build(tier)) >= 2
        for flags in ([], [disable]):
            exe = root / "callback"
            subprocess.run([cc, tier, *flags, source, "-o", exe], check=True)
            subprocess.run([exe], check=True)
