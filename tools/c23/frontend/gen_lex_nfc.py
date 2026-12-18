#!/usr/bin/env python3
"""Regenerate the Unicode 16.0 canonical normalization tables; no runtime dependency."""

from pathlib import Path
import unicodedata as ud

if ud.unidata_version != "16.0.0":
    raise SystemExit("generate with Python Unicode database 16.0.0")
pairs = []
decomp = []
classes = []
for i in range(0x110000):
    c = chr(i)
    cls = ud.combining(c)
    if cls:
        if classes and classes[-1][1] + 1 == i and classes[-1][2] == cls:
            classes[-1][1] = i
        else:
            classes.append([i, i, cls])
    if 0xAC00 <= i < 0xAC00 + 11172:
        continue  # algorithmic Hangul
    data = ud.decomposition(c)
    if data and not data.startswith("<"):
        parts = [int(s, 16) for s in data.split()]
        assert len(parts) <= 2
        decomp.append((i, parts[0], parts[1] if len(parts) > 1 else 0))
        if len(parts) == 2 and ud.normalize("NFC", "".join(map(chr, parts))) == c:
            pairs.append((*parts, i))
with Path(__file__).with_name("lex_nfc_data.inc").open("w") as f:
    f.write(
        "/* Generated Unicode 16.0 canonical normalization data; see gen_lex_nfc.py. */\n"
    )
    for name, rows in [("ccc", classes), ("decomps", decomp), ("comps", sorted(pairs))]:
        f.write("static const UEntry " + name + "[] = {\n")
        for i in range(0, len(rows), 5):
            f.write(
                "  "
                + ",".join("{0x%x,0x%x,0x%x}" % tuple(x) for x in rows[i : i + 5])
                + ",\n"
            )
        f.write("};\n")
