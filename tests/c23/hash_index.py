#!/usr/bin/env python3
"""Check the permanent blocked macro filter, including exact expansions."""
import argparse
import os
from pathlib import Path
import subprocess
import re
import tempfile


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cc", required=True)
    args = parser.parse_args()
    # Ordinary large-header workloads, with mixed object/function macros,
    # redundant definitions, replacement lists, nested restores and absent
    # names, including a non-ASCII semantic identifier and token pasting.
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        header = root / "names.h"
        header.write_text("#ifndef NAMES_H\n#define NAMES_H\n" +
                          "".join(f"#define value_{i} {i}\n" for i in range(1200)) +
                          "#define JOIN_I(a,b) a ## b\n#define JOIN(a,b) JOIN_I(a,b)\n"
                          "#define TWICE(x) ((x)+(x))\n#define π 17\n#endif\n")
        source = root / "case.c"
        source.write_text(
            '#include "names.h"\n#include "names.h"\n'
            '#pragma push_macro("value_71")\n#undef value_71\n#define value_71 19\n'
            '#pragma push_macro("value_71")\n#undef value_71\n#define value_71 23\n'
            '#if value_71 != 23\n#error bad replacement\n#endif\n'
            '#pragma pop_macro("value_71")\n'
            '#if value_71 != 19\n#error bad inner restore\n#endif\n'
            '#pragma pop_macro("value_71")\n'
            '#if value_71 != 71\n#error bad outer restore\n#endif\n'
            '#pragma push_macro("absent_name")\n#define absent_name 1\n'
            '#pragma pop_macro("absent_name")\n'
            '#if defined(absent_name)\n#error absent macro did not restore\n#endif\n'
            '#undef value_5\n#define value_5 5\n#define value_5 5\n'
            '#if !defined(value_1171) || \\u03c0 != 17\n#error missing macro\n#endif\n'
            'unsigned values[] = {\n' +
            "".join(f"TWICE(JOIN(value_,{i})),\n" for i in range(1200)) +
            '};\nunsigned missing_5=9;\nint main(void){return values[71]!=142 || missing_5!=9;}\n'
        )
        invalid = root / "invalid.c"
        invalid.write_text('#include "names.h"\n#define value_71 42\n'
                           '#define INVALID(a,b) a+b\nINVALID(1)\n')
        env = dict(os.environ, SOURCE_DATE_EPOCH="0")

        def run(path, opts, success=True):
            result = subprocess.run([args.cc, "-std=gnu23", *opts, str(path)],
                                    env=env, capture_output=True, timeout=30)
            assert (result.returncode == 0) == success, (opts, result.stderr)
            return result

        tokens = run(source, ["-E", "-P"])
        # Exact token expansion for every ordinary macro, including the
        # restored value_71 and the undefined/redefined value_5.
        compact = re.sub(rb"\s+", b"", tokens.stdout)
        expected = b"unsignedvalues[]={" + b"".join(
            f"(({i})+({i})),".encode() for i in range(1200)
        ) + b"};"
        assert expected in compact, tokens.stdout
        dump = run(source, ["-E", "-dM"]).stdout.splitlines()
        assert all(f"#define value_{i} {i}".encode() in dump for i in range(1200))
        assert not any(line.startswith(b"#define absent_name") for line in dump)
        names = [line.split(b" ", 2)[1].split(b"(", 1)[0] for line in dump]
        assert names == sorted(names), names
        run(source, ["-fsyntax-only"])
        error = run(invalid, ["-E", "-P"], success=False)
        assert b"value_71 redefined" in error.stderr, error.stderr
        assert b"INVALID" in error.stderr, error.stderr
        print("PASS: blocked macro hash index preserves large-header tokens, dump, parse, restore and diagnostics")


if __name__ == "__main__":
    main()
