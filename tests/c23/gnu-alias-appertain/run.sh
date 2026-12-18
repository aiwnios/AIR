#!/bin/sh
set -eu
cc=$1
ref=$2
base=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

# Check ELF targets rather than just parsing declarations or comparing
# function pointers (a C optimizer can assume distinct external names).
symbol() {
    awk -v sym="$1" '$8 == sym && $7 != "UND" {print $2,$3,$4,$7}' "$tmp/symbols"
}
alias_of() {
    actual=$(symbol "$1")
    test -n "$actual" && test "$actual" = "$(symbol "$2")"
}
check_elf() {
    readelf -Ws "$1" >"$tmp/symbols"
}
for opt in -O0 -O2; do
    "$cc" -std=gnu23 -Werror "$opt" -c "$base/valid.c" -o "$tmp/valid.o"
    check_elf "$tmp/valid.o"
    for f in leading_fn identifier_fn legacy_fn legacy_spec_fn; do
        alias_of "$f" target_fn
    done
    grep -Eq 'FUNC[[:space:]]+WEAK.*[[:space:]]legacy_fn$' "$tmp/symbols"
    for v in leading_obj identifier_obj legacy_renamed; do
        alias_of "$v" target_obj
    done
    alias_of legacy_ptr target_ptr
    alias_of identifier_array target_array
    alias_of legacy_array target_array
    "$ref" -std=gnu11 "$opt" "$base/client.c" "$tmp/valid.o" -o "$tmp/test"
    "$tmp/test"
done

"$cc" -std=gnu23 -pedantic-errors -c "$base/type-only.c" -o "$tmp/types.o" 2>"$tmp/errors"
test "$(grep -c 'alias.*does not apply to types' "$tmp/errors")" -eq 10
check_elf "$tmp/types.o"
if grep -Eq '[[:space:]]not_(result|suffix|pointer|array|obj)_alias$' "$tmp/symbols"; then
    exit 1
fi
alias_of true_fn_alias target_fn
alias_of true_obj_alias target_obj
test -n "$(symbol ordinary_fn)"
test "$(symbol ordinary_fn)" != "$(symbol target_fn)"
test -n "$(symbol ordinary_obj)"

"$cc" -std=gnu23 -Werror -Wno-attributes -c "$base/type-only.c" -o "$tmp/quiet.o" 2>"$tmp/errors"
test ! -s "$tmp/errors"
cmp "$tmp/types.o" "$tmp/quiet.o"
if "$cc" -std=gnu23 -Werror -c "$base/type-only.c" -o "$tmp/bad.o" 2>"$tmp/errors"; then
    exit 1
fi
grep -q 'error:.*alias.*does not apply to types' "$tmp/errors"
test ! -f "$tmp/bad.o"
cat >"$tmp/bad.c" <<'EOT'
int [[gnu::alias]] bad1(void);
int [[gnu::alias("x", "y")]] bad2(void);
EOT
if "$cc" -std=gnu23 -c "$tmp/bad.c" -o "$tmp/bad.o" 2>"$tmp/errors"; then
    exit 1
fi
test "$(grep -c "wrong number of arguments.*'alias'" "$tmp/errors")" -eq 2
test ! -f "$tmp/bad.o"
