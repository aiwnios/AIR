#!/bin/sh
set -eu
candidate=$1
reference=$2
root=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
cd "$tmp"
"$reference" -std=c23 -O2 "$root/dynamic.c" -pthread -ldl -o loader
for opt in O0 O2; do
    for direction in native-provider native-consumer; do
        provider=$candidate
        consumer=$reference
        if [ "$direction" = native-consumer ]; then
            provider=$reference
            consumer=$candidate
        fi
        "$provider" -std=c23 -"$opt" -fPIC -c "$root/provider.c" -o provider.o
        "$consumer" -std=c23 -"$opt" -fPIC -c "$root/consumer.c" -o consumer.o
        readelf -rW provider.o | grep -q R_X86_64_TLSGD
        readelf -rW consumer.o | grep -q R_X86_64_TLSGD
        "$provider" -shared -Wl,-z,text -Wl,-soname,libprovider.so provider.o -o libprovider.so
        "$consumer" -shared -Wl,-z,text -Wl,-rpath,'$ORIGIN' consumer.o -L. -lprovider -o libconsumer.so
        readelf -rW libconsumer.so | grep -q R_X86_64_DTPMOD64
        readelf -rW libconsumer.so | grep -q R_X86_64_DTPOFF64
        ./loader ./libconsumer.so
        printf 'PASS: dlopen %s %s\n' "$direction" "$opt"
        for model in pie no-pie; do
            picflag=-fPIE
            if [ "$model" = no-pie ]; then picflag=-fno-pie; fi
            "$candidate" -std=c23 -"$opt" "$picflag" -c "$root/executable.c" -o main.o
            "$candidate" -"$model" -Wl,-z,text main.o provider.o consumer.o -o exe
            readelf -lW exe | grep -q TLS
            if readelf -dW exe | grep -q TEXTREL; then exit 30; fi
            ./exe
            printf 'PASS: executable %s %s %s\n' "$model" "$direction" "$opt"
        done
    done
done


cat > invalid-block.c <<'EOF_BAD'
int f(void) { thread_local int automatic; return automatic; }
EOF_BAD
cat > invalid-redecl.c <<'EOF_BAD'
extern int conflicted;
thread_local int conflicted;
EOF_BAD
cat > invalid-address.c <<'EOF_BAD'
thread_local int singleton;
int *ordinary = &singleton;
EOF_BAD
for bad in invalid-block invalid-redecl invalid-address; do
    if "$candidate" -std=c23 -c "$bad.c" -o bad.o 2>diagnostic; then
        printf 'FAIL: accepted %s\n' "$bad" >&2
        exit 31
    fi
    grep -q '^.*error:.*thread-local' diagnostic
done
