#!/usr/bin/env python3
"""The default macro index must not change exact preprocessing/diagnostics."""
import argparse
import os
from pathlib import Path
import subprocess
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
        cases = [
            (source, ["-E", "-P"], 0),
            (source, ["-E", "-dM"], 0),
            (source, ["-fsyntax-only"], 0),
            (invalid, ["-E", "-P"], 1),
        ]
        for path, opts, expected in cases:
            results = []
            for mode in (None, "0", "1"):
                env = dict(os.environ, SOURCE_DATE_EPOCH="0")
                env.pop("AIWN_FE_HASH_INDEX", None)
                if mode is not None:
                    env["AIWN_FE_HASH_INDEX"] = mode
                run = subprocess.run([args.cc, "-std=gnu23", *opts, str(path)],
                                     env=env, capture_output=True, timeout=30)
                assert (run.returncode != 0) == expected, (opts, mode, run.stderr)
                results.append((run.returncode, run.stdout, run.stderr))
            assert results[0] == results[1] == results[2], (path, opts)
        assert b"value_71 redefined" in results[0][2], results[0][2]
        print("PASS: default macro hash index preserves large-header tokens, dump, parse, restore and diagnostics")


if __name__ == "__main__":
    main()
