#!/bin/sh
set -eu
native=$1
gcc=$2
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

cat >"$tmp/unrelated.c" <<'C'
static inline __attribute__((always_inline)) int unused(int n) {
  int r;
  asm("movl %1,%0":"=r"(r):"i"(n));
  return r;
}
asm(".macro emit value\n"
    ".irp name, aaa, bbb\n"
    ".ifc \\name, bbb\n"
    ".long \\value\n"
    ".endif\n"
    ".endr\n"
    ".endm\n"
    ".pushsection .check_payload,\"a\"\n"
    "emit 19\n"
    ".popsection\n");
int main(void) { return 0; }
C
cat >"$tmp/referenced.c" <<'C'
#if KEEP
__attribute__((used))
#endif
static inline int target(void) { return 19; }
asm(".irp name, target\n"
    ".globl bridge\n"
    "bridge:\n"
    "jmp \\name\n"
    ".endr\n");
int bridge(void);
int main(void) { return bridge()!=19; }
C

for tool in "$native" "$gcc"; do
    for opt in 0 2; do
        "$tool" -std=gnu11 -O"$opt" "$tmp/unrelated.c" -o "$tmp/run"
        "$tmp/run"
        if nm "$tmp/run" | grep -q ' unused$'; then
            echo 'unrelated asm kept an unused static inline' >&2
            exit 1
        fi
        objcopy -O binary -j .check_payload "$tmp/run" "$tmp/payload"
        test "$(od -An -tx1 "$tmp/payload" | tr -d ' \n')" = 13000000
        "$tool" -std=gnu11 -O"$opt" -DKEEP=1 "$tmp/referenced.c" -o "$tmp/run"
        "$tmp/run"
    done
done
# Preserve the existing native extension for a concrete raw spelling,
# even without GCC's explicit used attribute requirement.
"$native" -std=gnu11 -O2 "$tmp/referenced.c" -o "$tmp/run"
"$tmp/run"
