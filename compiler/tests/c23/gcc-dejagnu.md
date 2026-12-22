# Original GCC DejaGnu tests with the native AIR compiler

This gate uses the GNU **DejaGnu** `runtest` and GCC's own `gcc.dg/dg.exp`,
`lib/gcc.exp`, GCC driver probes, target selectors, diagnostic regexes, and
execution comparisons. It does not interpret `dg-*` to replace the tests or
rewrite GCC tests. A small generated `site.exp` supplies `GCC_UNDER_TEST` and
an ordinary native Unix target board as described by the
[GCC testing guide](https://gcc.gnu.org/install/test.html) and the
[GNU DejaGnu manual](https://www.gnu.org/software/dejagnu/manual/).

Prerequisites on Linux x86-64: Python, GNU DejaGnu 1.6.3, Expect 5.45.4, Tcl
8.6, GNU binutils, strace, and the original AIR C target driver/compiler built
from a frozen AIR source snapshot. The vetted runtime gate also needs
bubblewrap with working user/PID/network namespaces. Supply a clean, fully
materialized `gcc/testsuite` at GCC commit
`5115c7e447fc07457443df874bf57840e8316d5f` (109,173 tracked suite paths).

```sh
C=/path/to/gcc-source
A=/path/to/frozen-air/build/aircc
P=/path/to/dejagnu-root/usr
MODE=smoke # c23-compile, or vetted-run (isolated and opt-in)
python3 tests/c23/gcc_dejagnu.py --gcc-source "$C" --cc "$A" \
  --out /tmp/air-dejagnu --mode "$MODE" \
  --runtest "$P/bin/runtest" --expect-library-dir "$P/lib/expect5.45.4"
python3 tests/c23/gcc_dejagnu.py --gcc-source "$C" --baseline \
  --out /tmp/gcc-dejagnu --mode "$MODE" \
  --runtest "$P/bin/runtest" --expect-library-dir "$P/lib/expect5.45.4"
```

If `runtest` and Expect are normally installed, omit the last line's two
path overrides. Use new output directories on every run. `--include-dir`
can name the matching frozen bundled headers when using self-hosted binary
artifacts that do not have the ordinary CMake include directory. For a narrow
selection, use `--mode custom-compile --case some.c --case other.c` with exact
`gcc.dg` basenames; the gate rejects `dg-do run` and ambiguous/default actions.
`c23-compile` selects the exact existing `c23-*`, `gnu23-*`, and `bitint-*`
`gcc.dg` C files with explicit compile/preprocess/assemble actions and reports
which names were omitted. It is not the complete GCC testsuite. `vetted-run`
only runs the pinned `c23-bool-{1,2}.c` and `c23-constexpr-2a.c`
fixtures (the latter uses `c23-constexpr-2b.c` as an additional translation
unit), with no network or normal home mounted. General execution of
arbitrary tests is not enabled.

The AIR process wrapper audits target compiler children and file opens. GCC
or Clang source compilation, legacy AIR bridge invocations, and LLVM files
are rejected; PATH traps catch unintended harness calls outside the wrapper.
An exact host GCC runtime-library *path* query and an object-only hosted link
backed by an actual GNU ld child are recorded separately and allowed. Do not
interpret a host query or link as using GCC to compile a test. Original
`gcc.sum`, `gcc.log`, `site.exp` and raw `runtest.stdout` are kept: the runner's
`report.json` separates DejaGnu assertions, unique source names reaching the
compiler, and unique files reaching the AIR frontend. `FAIL`, `UNSUPPORTED`,
and source filters are never rewritten to `PASS`. The footer can report that
DejaGnu did not recognize the compiler version banner: AIR identifies as AIR,
not as an installed GCC release.

### User-local tool extraction on Arch Linux

No privileged install is needed. On the tested machine the signed sync
database resolved `extra/dejagnu` 1.6.3-21 and `extra/expect` 5.45.4-5. Use
`pacman -Sp --print-format '%l' extra/dejagnu extra/expect` to discover the
configured mirror package URLs (verify current metadata before downloading).
Fetch both each `.pkg.tar.zst` and its detached `.sig`. Compare SHA-256 with
`pacman -Sii extra/<name>` metadata, then verify the signature against the
installed Arch Linux keyring. For an ASCII-armored distro keyring, import it
into a temporary GnuPG home, then export a binary keyring for `gpgv`:

```sh
mkdir -m 700 ./keys
mkdir -p ./tool-root
gpg --homedir "$PWD/keys" --batch --import /usr/share/pacman/keyrings/archlinux.gpg
gpg --homedir "$PWD/keys" --batch --export > "$PWD/arch-public.gpg"
for f in dejagnu-*.pkg.tar.zst expect-*.pkg.tar.zst; do
  gpgv --keyring "$PWD/arch-public.gpg" "$f.sig" "$f" || exit 1
  bsdtar -xf "$f" --no-same-owner -C ./tool-root usr || exit 1
done
```

After the separate sync-metadata hash and signature checks, use
`P=$PWD/tool-root/usr` above. The underlying Tcl runtime must already be
available on the host. This only copies files into the selected local tool
folder and does not change installed packages or system signing policy.

### First audited results

The 365-file compile-only selection used the same pinned upstream tree and
ordinary Unix board in both arms. Counts below are DejaGnu assertions, not
distinct translations:

| Compiler | PASS | FAIL | UNSUPPORTED | UNRESOLVED |
| --- | ---: | ---: | ---: | ---: |
| AIR with the new DejaGnu driver flags | 173 | 1,642 | 29 | 30 |
| GCC 16.2.1, control only | 1,914 | 4 | 9 | 0 |

AIR attempted 336 distinct test files and actually invoked its C frontend
on 267 of them. The 379 driver invocations had zero prohibited fallback
events. The separately isolated two-file runtime job passed all four
DejaGnu assertions in both arms. Private GCC tree dump tests are not
evidence of portable C errors; they remain reported as upstream records,
including unresolved/failed assertions where applicable.

### Scalable C-suite profiles

The historical `c23-compile` selector still has exactly the same policy for
longitudinal comparisons. For wider GCC measurements select one profile and
run it once with `--baseline` and once with `--cc`, using the same `--shard`
and `--case` options. All the profiles below use Bubblewrap, including compile
profiles. Source, tools and compiler are read-only; no network or ordinary
home is mounted.

| Profile | Genuine upstream driver | Inputs |
|---|---|---|
| `standards-compile` | `gcc.dg/dg.exp` | `c23-*`, `c2x-*`, `gnu23-*`, `gnu2x-*`, `bitint-*`; nonexecuting actions including link |
| `standards-execute` | `gcc.dg/dg.exp` | The same prefixes, explicit run actions |
| `dg-torture-compile` | `gcc.dg/torture/dg-torture.exp` | Nonexecuting C cases |
| `dg-torture-execute` | `gcc.dg/torture/dg-torture.exp` | Explicit run C cases |
| `c-torture-compile` | `gcc.c-torture/compile/compile.exp` | C cases with the upstream assembler default or explicit nonexecuting actions |
| `c-torture-execute` | `gcc.c-torture/execute/execute.exp` | C cases with the upstream run default or explicit run actions |

The pinned GCC revision has no `gcc.dg/c2x-*` files. Prefix coverage, the
number eligible before sharding, excluded actions, and the exact selected files
are reported. No tests are borrowed from a different revision. Unlisted
directories, including `c-c++-common` and nested target-specific drivers, are
not covered by these profiles. Qualified DejaGnu selectors distinguish
same-name cases in different directories without altering upstream Tcl.

`--shard 2/25` selects every 25th eligible filename beginning with the
second, in stable sorted order. Use the same shard count with indices 1
through 25 for full profile coverage, and increase `--timeout` for slow
torture shards. To reproduce a subset, repeat `--case name.c` using exact
basenames within the chosen profile. An explicitly requested incompatible
action is rejected, rather than silently removed.

Example:

```sh
python3 tests/c23/gcc_dejagnu.py --gcc-source "$C" --cc "$A" \
  --mode c-torture-execute --shard 2/25 --timeout 900 \
  --out /tmp/air-gcc-execute-02
```

Read raw PASS, FAIL, UNSUPPORTED, and UNRESOLVED as separate DejaGnu
assertions, not counts of distinct cases. A torture case may have multiple
assertions per optimization level. Use `selected_without_results` and
`files_with_native_frontend` when assessing coverage. A fully unsupported
selection reports `no-applicable-tests`, not a pass and not a broken
harness. A missing result or UNTESTED can also leave a run `incomplete`.

### Measured expanded-profile baseline

Frozen AIR `eb5b539`, GCC 16.2.1, pinned GCC 15.2 tests, DejaGnu 1.6.3 /
Expect 5.45.4, x86-64 Unix. Both compilers selected the same cases for each
row. Tuple order is **PASS / FAIL / UNSUPPORTED / UNRESOLVED / ERROR**.

| Profile (selection) | Cases | GCC | AIR |
|---|---:|---|---|
| Historical `c23-compile` | 365 | 1914 / 4 / 9 / 0 / 0 | 240 / 1608 / 26 / 30 / 0 |
| `standards-compile` (all) | 367 | 1924 / 4 / 9 / 0 / 0 | 240 / 1618 / 26 / 30 / 0 |
| `standards-execute` (1/25) | 3 | 6 / 0 / 0 / 0 / 0 | 2 / 2 / 0 / 2 / 0 |
| `dg-torture-compile` (1/25) | 36 | 289 / 0 / 13 / 0 / 0 | 64 / 133 / 9 / 18 / 0 |
| `dg-torture-execute` (1/25) | 41 | 567 / 0 / 40 / 0 / 0 | 96 / 129 / 40 / 137 / 10 |
| `c-torture-compile` (1/25) | 80 | 589 / 0 / 0 / 0 / 0 | 220 / 209 / 0 / 0 / 0 |
| `c-torture-execute` (1/25) | 68 | 998 / 0 / 0 / 0 / 0 | 368 / 179 / 0 / 179 / 0 |

The two additional standards compilation cases are `c23-nullptr-6.c` and
`gnu23-typeof-1.c`, both using the upstream default compile action. They add
ten assertions, all passing on GCC and failing on AIR. Torture profiles
probe the compiler and choose different optimization/target combinations, so
these totals do not share an assertion denominator. Keep raw driver statuses
and match exact case/optimization pairs for regression comparisons.

The ten AIR torture driver errors are genuine upstream `hard_float` probe
failures. The probe tries to read GCC's `-fdump-rtl-expand` artifact after
AIR rejects that option. They were not changed to UNSUPPORTED or credited as
passes. The native `-g` and `-funroll-loops` flag rejections are the highest
volume torture blockers in these shards. Passing or failing these shards
does not measure the remaining 24 shards.

### `for` initializer declaration diagnostics

To check the C23 removal of the earlier restriction to automatic and register
objects, use the pinned `custom-compile` profile with the original
`c99-fordecl-2.c`, `c99-fordecl-3.c`, and `c23-fordecl-1.c` through
`c23-fordecl-4.c` (repeat `--case` once per file). On `4dc08e3`, the six files
had 11 PASS and 18 FAIL: nine missing errors in strict C99 and nine missing
`-Wc11-c23-compat` warnings in C23. The updated parser makes all 29 assertions
pass. The native runtime fixture additionally checks that declarations work in
C23, that references to existing tags do not warn, and that strict C99 still
accepts an anonymous record type with an automatic object as its sole binding.
