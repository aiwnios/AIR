"""Check compact, promoted and expanded ordinary/tag scope bindings."""
from pathlib import Path
import subprocess as sp
import sys
import tempfile


def binding_hash(name):
    value = 2166136261
    for byte in name.encode("ascii"):
        value = ((value ^ byte) * 16777619) & 0xFFFFFFFF
    return value


def ordered(names):
    # The parser walks buckets ascending and each bucket newest-first.
    return sorted(reversed(names), key=lambda name: binding_hash(name) & 63)


def main():
    cc = Path(sys.argv[1]).resolve()
    reference = Path(sys.argv[2]).resolve() if len(sys.argv) > 2 else None
    with tempfile.TemporaryDirectory(prefix="aircc-scope-bindings-") as work:
        root = Path(work)

        def compile_c(*args, status=0, product=None):
            rc = sp.run([cc, *args], cwd=root, text=True, capture_output=True)
            assert rc.returncode == status, (args, rc.returncode, rc.stderr)
            if reference:
                artifact = (root / product).read_bytes() if product else None
                base = sp.run([reference, *args], cwd=root, text=True, capture_output=True)
                assert (rc.returncode, rc.stdout, rc.stderr) == (
                    base.returncode, base.stdout, base.stderr
                ), (args, rc.stderr, base.stderr)
                if product:
                    assert artifact == (root / product).read_bytes(), (args, product)
            return rc

        # Exact FNV-1a collision, with ordinary identifiers and tags sharing
        # spelling in each of two scopes. Both big child tables promote.
        left = "collision_key_a4cb3a2e0dcf74af"
        right = "collision_key_b6abb05df554b85e"
        assert binding_hash(left) == binding_hash(right)
        more = "".join(
            f"struct tag_{i} {{ int v; }}; enum {{ value_{i} = {i} }};\n"
            for i in range(260)
        )
        (root / "runtime.c").write_text(
            "int main(void) {\n"
            f"  struct {left} {{ int x; }}; struct {right} {{ int y; }};\n"
            f"  struct {left} l = {{17}}; struct {right} r = {{23}};\n"
            f"  int {left} = 7; int {right} = {left} - 2;\n"
            "  int seen;\n"
            "  {\n"
            f"    struct {left} {{ int y; }}; struct {right} {{ int x; }};\n"
            f"    enum {{ {left} = 31, {right} = 37 }};\n"
            f"    {more}"
            f"    struct {left} l = {{11}}; struct {right} r = {{19}};\n"
            f"    seen = l.y + r.x + {left} + {right} + value_259;\n"
            "  }\n"
            f"  return seen != 357 || l.x + r.y + {left} + {right} != 52;\n"
            "}\n"
        )
        for opt in ("-O0", "-O2"):
            compile_c("-std=c23", opt, "-c", "runtime.c", "-o", "runtime.o",
                      product="runtime.o")
            compile_c("runtime.o", "-o", "runtime")
            sp.run([root / "runtime"], cwd=root, check=True)

        groups = ([left, "a", "z", right],
                  [left, "a", "z", right, "extra"],
                  [left, "a", "z", right, *(f"slot_{i}" for i in range(260))])
        for names in groups:
            assert len({binding_hash(name) & 63 for name in names}) > 1
            declarations = "\n".join(f"int {name} = 0;" for name in names)
            file = root / "warnings.c"
            file.write_text(f"int f(void) {{\n{declarations}\nreturn 0;\n}}\n")
            flags = ("-std=c23", "-Wunused-variable", "-fsyntax-only", "warnings.c")
            warnings = compile_c(*flags).stderr.splitlines()
            assert [line.split("'")[1] for line in warnings] == ordered(names), warnings
            error = compile_c(*flags, "-Werror", status=1).stderr.splitlines()
            assert len(error) == 1 and f"unused variable '{ordered(names)[0]}'" in error[0], error

            file.write_text(f"int f(void) {{\n{declarations}\nint {left} = 1;\nreturn {left};\n}}\n")
            error = compile_c("-std=c23", "-fsyntax-only", "warnings.c", status=1).stderr
            assert f"redeclaration of '{left}'" in error, error

        # Interleave ordinary-name and tag diagnostics at the shared bucket,
        # both below and above the promotion threshold for ordinary names.
        for names in ([left, "a", right], [left, "a", right, "z", "extra"]):
            (root / "for-init.c").write_text(
                f"void f(void) {{ for (enum {left} {{{','.join(names)}}} i = 0; i; ++i) {{}} }}\n"
            )
            warnings = compile_c("-std=c11", "-Wc11-c23-compat", "-fsyntax-only",
                                 "for-init.c").stderr.splitlines()
            expected = []
            for bucket in range(64):
                expected.extend(name for name in ordered(names)
                                if binding_hash(name) & 63 == bucket)
                if binding_hash(left) & 63 == bucket:
                    expected.append(f"enum {left}")
            assert [line.split("'")[1] for line in warnings] == expected, warnings


if __name__ == "__main__":
    main()
