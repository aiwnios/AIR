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
        for tier in ("-O0", "-O1", "-Og", "-Os", "-Oz"):
            assert build(tier, compiler=compiler) == build(tier, enable, compiler=compiler)
            assert not promoted(build("-O2", tier, compiler=compiler))
