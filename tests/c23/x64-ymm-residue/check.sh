#!/bin/sh
set -eu
AIR=$1
HOST=${2:-gcc}
D=$(dirname "$0")
T=$(mktemp -d)
trap 'rm -rf "$T"' EXIT
"$AIR" -c "$D/residue.S" -o "$T/airresidue.o"
"$HOST" -c "$D/residue.S" -o "$T/hostresidue.o"
for opt in -O0 -O2 -O3; do
  for extra in '' '-fconserve-stack'; do
    tag=$(printf '%s%s' "$opt" "$extra" | tr -d ' -')
    for side in producer consumer observer; do
      "$AIR" -std=c23 -mavx2 $opt $extra -c "$D/$side.c" -o "$T/air_${tag}_$side.o"
      "$HOST" -std=c23 -mavx2 $opt $extra -c "$D/$side.c" -o "$T/host_${tag}_$side.o"
    done
    for pair in 'air air air' 'air host host' 'host air host' 'host host air'; do
      set -- $pair
      "$HOST" "$T/${1}_${tag}_producer.o" "$T/${2}_${tag}_consumer.o" \
        "$T/${3}_${tag}_observer.o" "$T/hostresidue.o" -o "$T/probe"
      "$T/probe" || { rc=$?; echo "$tag: $1 producer / $2 consumer / $3 observer failed $rc" >&2; exit "$rc"; }
    done
    "$HOST" "$T/air_${tag}_producer.o" "$T/air_${tag}_consumer.o" \
      "$T/air_${tag}_observer.o" "$T/airresidue.o" -o "$T/probe"
    "$T/probe" || { rc=$?; echo "$tag: air all-native failed $rc" >&2; exit "$rc"; }
    echo "$tag: mixed stack residues OK"
  done
done
