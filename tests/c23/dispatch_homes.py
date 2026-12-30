"""Private, call-live switch locals and negative controls for SysV x64."""
from pathlib import Path
import re
import subprocess as sp
import sys
import tempfile

cc = Path(sys.argv[1]).resolve()
on = "--air-c-dispatch-homes"
off = "--no-air-c-dispatch-homes"


def dispatch(name, decl="unsigned x = seed;", pre="", call="mix(seed)", cases=64):
    # Give the selected dispatch a closed block-local home in each arm.
    # Ordinary SysV promotion already keeps x live across calls; this
    # separately witnesses the opt-in provenance policy.
    arms = "\n".join(f"case {i}: {{ unsigned temp = x + seed; x = (temp ^ {2*i+1}u) + temp + {i}; break; }}" for i in range(cases))
    return f"""
unsigned {name}(unsigned seed) {{
    {decl}
    {pre}
    for (unsigned j = 0; j < 5; ++j) {{
        switch (({call}+j)&63) {{
            {arms}
            default: x ^= 17;
        }}
    }}
    return x;
}}
"""


unit = """
extern unsigned mix(unsigned);
extern void touch(unsigned *);
""" + dispatch("hot") + dispatch("escape", pre="touch(&x);") + dispatch(
    "observable", decl="volatile unsigned x = seed;"
) + dispatch("small", cases=63) + dispatch("no_call", call="seed") + dispatch(
    "bypass", decl="unsigned x;", pre="if (seed) x = seed;"
)
# bypass has a path without a definition. Never execute that path.
driver = """
#include <stdio.h>
unsigned hot(unsigned), escape(unsigned), observable(unsigned), small(unsigned);
unsigned no_call(unsigned), bypass(unsigned);
unsigned mix(unsigned x) { return x * 1664525u + 1013904223u; }
void touch(unsigned *x) { *x ^= 0xDEADBEEFu; }
int main(void) {
    unsigned h = 0;
    for (unsigned i = 1; i <= 4096; ++i) {
        h = mix(h + hot(i)) ^ escape(i);
        h = mix(h + observable(i)) ^ small(i);
        h = mix(h + no_call(i)) ^ bypass(i);
    }
    printf("%u\\n", h);
}
"""


with tempfile.TemporaryDirectory() as tmp:
    root = Path(tmp)
    (root / "unit.c").write_text(unit)
    (root / "main.c").write_text(driver)

    def run(*cmd):
        return sp.check_output(cmd, cwd=root, text=True)

    def obj(*flags):
        run(cc, *flags, "-c", "unit.c", "-o", "unit.o")
        return (root / "unit.o").read_bytes()

    run("cc", "-O2", "main.c", "unit.c", "-o", "oracle")
    expected = run("./oracle")
    for tier in ("-O2", "-O3"):
        default = obj(tier)
        assert default == obj(tier, on, off)
        for veto in ("--no-air-c-scoped-mem2reg", "--no-air-c-block-provenance",
                     "--no-air-var-home-reuse", "-g", "-fasynchronous-unwind-tables"):
            assert obj(tier, veto) == obj(tier, on, veto), (tier, veto)
        run(cc, tier, on, "-S", "-fverbose-asm", "unit.c", "-o", "unit.s")
        text = (root / "unit.s").read_text()
        assert re.findall(r"AIR C dispatch homes (\w+): call-live=(\d+)", text) == [("hot", "1")]
        homes = re.search(r"AIR C block provenance hot: homes=(\d+) reads=(\d+) writes=(\d+)", text)
        assert homes and all(int(n)>0 for n in homes.groups()), (tier, text)
        enabled = obj(tier, off, on)
        assert enabled == obj(tier, on)
        # Both -O2 and -O3 enable dispatch block provenance by default; verify
        # a distinct positive machine-code witness against explicit opt-out.
        if tier == "-O2":
            assert enabled != obj(tier, "--no-air-c-block-provenance")
        run("cc", "-O2", "main.c", "unit.o", "-o", "app")
        assert run("./app") == expected
    assert obj("-O1") == obj("-O1", on)

    # More than 1,024 blocks. The escaped object must remain in memory
    # while the private accumulator can survive calls in an AirVar.
    arms = "\n".join(
        f"case {i}: x = (x ^ {i*3+1}u) + {i+7}u; break;" for i in range(1100)
    )
    wide = """
extern void touch(unsigned *);
unsigned wide(unsigned seed) {
    unsigned x = seed, exposed = seed + 1;
    for (unsigned j = 0; j < 3; ++j) {
        touch(&exposed);
        switch (seed + j) {
""" + arms + """
        default: x ^= exposed;
        }
    }
    return x + exposed;
}
"""
    (root / "wide.c").write_text(wide)
    (root / "driver.c").write_text("""
#include <stdio.h>
unsigned wide(unsigned);
void touch(unsigned *x) { *x = *x * 33u + 17u; }
int main(void) {
    unsigned h = 0;
    for (unsigned i = 0; i <= 1100; ++i) h = h * 33u + wide(i);
    printf("%u\\n", h);
}
""")
    run("cc", "-O2", "driver.c", "wide.c", "-o", "oracle")
    run(cc, "-O3-aggressive", "-S", "-fverbose-asm", "wide.c", "-o", "wide.s")
    text = (root / "wide.s").read_text()
    assert re.search(r"AIR scoped C mem2reg wide: locals=[1-9]", text)
    run(cc, "-O3-aggressive", "-c", "wide.c", "-o", "wide.o")
    run("cc", "-O2", "driver.c", "wide.o", "-o", "app")
    assert run("./app") == run("./oracle")
