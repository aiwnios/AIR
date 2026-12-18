# C23 preprocessing validation

These gates link only the original common, lexical, and preprocessing modules.
There is no C parser, AST, LLVM IR, external compiler fallback or assembler in
the candidate executable. Tests below establish preprocessing behavior only.

## Reproducing the checks

From the complete integrated checkout:

```sh
python3 tests/c23/frontend/preprocess.py
python3 tests/c23/frontend/upstream_pp.py \
  --tinycc /path/to/tinycc --gcc-src /path/to/gcc \
  --clang-src tests/c23/clang/upstream --linux /path/to/linux \
  --json /tmp/air-pp-upstream.json
cc -std=gnu11 -O2 -Itools/c23/frontend \
   tools/c23/frontend/{common,lex,pp}.c tests/c23/frontend/pp_probe.c \
   -o /tmp/air-pp-probe
```

The Python runner normally builds the isolated probe itself; `--probe PATH`
selects a prebuilt one. A host GCC with C23 #embed support is used only to
produce independent reference preprocessing output for GCC fixtures. Byte
lists compressed by GCC into base64 directives are decoded by Python before
reference tokenization. Numeric byte tokens and C spelling are compared,
not pretty-print whitespace.

| Input | Verification | Result |
| --- | --- | --- |
| TinyCC `79ba990875c3c316f8cd06672896063e38f40887`, tests/pp | All 20 C output fixtures matched expected token streams. The remaining C fixture emitted its expected macro-redefinition warning on the correct source line. | 21/21 C fixtures |
| GCC `5115c7e447fc07457443df874bf57840e8316d5f`, c-c++-common/cpp | 22 positive files matched reference tokens in GNU23 mode; ten negative files rejected by both preprocessors; one #embed dependency set matched. Oracle GCC 16.2.1 20261122. | 33/33 selected fixtures |
| Clang C23 n3033, n3033_2 (pinned in tests/c23/clang) | Matched upstream CHECK spellings token-for-token across VA_OPT expansions; rejected the invalid paste at the edge of VA_OPT. | 2/2 selected fixtures |
| Linux v6.12, `adc218676eef25575469234709c2d87185ca223a` | Actual -dM endianness grep finds the little-endian definition; CC_NO_CLANG grep has no match. The unmodified cc-version.sh returns status 1, reporting unknown C compiler, as expected for this compiler's truthful identity. | 2 successful capability probes; 1 verified blocker |

The GCC cases are not a DejaGNU suite pass: no GCC run directives are executed,
the negative checks verify first rejection rather than the full wording/count
of diagnostics, and cases under other dialects or modes are not counted.
TinyCC assembler-preprocessing fixtures and Clang's negative diagnostic suite
are outside these figures.

## Kernel translation-unit preprocessing

Using Linux v6.12 x86-64 tinyconfig with 64BIT enabled, create a separate
GCC-configured reference build directory. Use Kbuild itself to capture the
actual source paths, generated includes, forced headers, and defines:

```sh
make -s -C "$LINUX" O="$OUT" tinyconfig
"$LINUX/scripts/config" --file "$OUT/.config" --enable 64BIT
make -s -C "$LINUX" O="$OUT" olddefconfig
make -s -C "$LINUX" O="$OUT" prepare lib/string.i kernel/sched/core.i
python3 tests/c23/frontend/kbuild_pp.py --kbuild-dir "$OUT" --probe /tmp/air-pp-probe \
  lib/string.i kernel/sched/core.i
python3 tests/c23/frontend/kbuild_pp.py --kbuild-dir "$OUT" --probe /tmp/air-pp-probe \
  --gnu-identity 16.2.1 lib/string.i kernel/sched/core.i
```

Default: **both fail** at include/linux/compiler_types.h:176 (unknown compiler).
With the **explicit reference identity only**, 64,978 and 809,289 tokens,
respectively, passed through our implementation. In particular linux/skbuff.h
embeds preprocessor conditionals inside a struct_group macro invocation.
The probe replays only the preprocessing portion; its JSON includes every
unmodeled Kbuild argument and the token-stream checksum. Passing that probe
does not mean that AIR satisfies the advertised GCC extension contract, that
GCC emits identical output, or that Kbuild can compile a kernel with AIR.
Reference preparation is done by the host toolchain, not by AIR.

## Remaining coverage

* No assembler CPP mode. Build checks that invoke the assembler (such as
  scripts/as-version.sh) must be implemented and measured separately.
* No full GCC/Clang diagnostic compatibility or `-fdirectives-only` gate.
* Cross-target predefines have not been verified. The numeric headers model
  the supported LP64 ABI; probes must not advertise GCC/Clang or unsupported
  ABI features silently.
* Attributes and builtins are reported from implementation allowlists.
  Amend the allowlists when actual lowering or semantic enforcement changes.
* Kernel and TinyCC translation, linkage, bootstrap, and runtime are separate
  gates. None is implied by these figures.
