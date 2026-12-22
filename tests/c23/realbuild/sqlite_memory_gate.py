#!/usr/bin/env python3
"""Check that native AIRcc can compile a pinned SQLite with bounded memory."""
import argparse
import hashlib
import os
from pathlib import Path
import platform
import resource
import signal
import subprocess
import sys
import tempfile
import time
import zipfile


ARCHIVE_SHA256 = "77823cb110929c2bcb0f5d48e4833b5c59a8a6e40cdea3936b99e199dbbe5784"
AMALGAMATION = "sqlite-amalgamation-3460100"
MIB = 1024 * 1024
ADDRESS_LIMIT = 768 * MIB
RSS_LIMIT_KIB = 512 * 1024
COMPILE_TIMEOUT = 90
# Bounds, not exact values: metadata legitimately grows when records are
# added, but the descriptor walk once re-registered shared types once per
# path (178,307 types and a 14.6 MiB sidecar for SQLite). The deduplicated
# registry currently produces 20,948 types, 6,668 members, 4,512 functions,
# 89,047 string bytes and a 1,693,631-byte artifact, so these caps keep
# 3-5x headroom while tripping immediately on exponential growth.
REFLECT_MAX_TYPES = 65536
REFLECT_MAX_MEMBERS = 32768
REFLECT_MAX_FUNCS = 16384
REFLECT_MAX_STRINGS = 512 * 1024
REFLECT_MAX_BYTES = 8 * MIB

SMOKE = r"""
#include "sqlite3.h"
#include <stdio.h>
#include <string.h>

int main(void) {
    sqlite3 *db = 0;
    sqlite3_stmt *stmt = 0;
    if (strcmp(sqlite3_libversion(), "3.46.1") ||
        sqlite3_open(":memory:", &db) != SQLITE_OK)
        return 1;
    if (sqlite3_exec(db, "CREATE TABLE t(k INTEGER PRIMARY KEY, v TEXT);"
                    "INSERT INTO t VALUES (7,'x'),(14,'x'),(21,'y');"
                    "CREATE INDEX vs ON t(v);", 0, 0, 0) != SQLITE_OK)
        return 2;
    if (sqlite3_prepare_v2(db, "SELECT sum(k),count(*) FROM t WHERE v IN ('x','y')",
                           -1, &stmt, 0) != SQLITE_OK)
        return 3;
    if (sqlite3_step(stmt) != SQLITE_ROW ||
        sqlite3_column_int(stmt, 0) != 42 ||
        sqlite3_column_int(stmt, 1) != 3 ||
        sqlite3_step(stmt) != SQLITE_DONE)
        return 4;
    if (sqlite3_finalize(stmt) != SQLITE_OK || sqlite3_close(db) != SQLITE_OK)
        return 5;
    puts("SQLite 3.46.1: sum=42 count=3");
    return 0;
}
"""


def sha256(path):
    digest = hashlib.sha256()
    with path.open("rb") as source:
        for chunk in iter(lambda: source.read(MIB), b""):
            digest.update(chunk)
    return digest.hexdigest()


def child_limits():
    resource.setrlimit(resource.RLIMIT_AS, (ADDRESS_LIMIT, ADDRESS_LIMIT))
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))


def compile_bounded(argv, work, env):
    start = time.monotonic()
    with subprocess.Popen(argv, cwd=work, env=env, preexec_fn=child_limits,
                          start_new_session=True) as child:
        try:
            status = child.wait(timeout=COMPILE_TIMEOUT)
        except subprocess.TimeoutExpired:
            try:
                os.killpg(child.pid, signal.SIGKILL)
            except ProcessLookupError:
                pass
            child.wait()
            raise RuntimeError(f"AIRcc compile exceeded {COMPILE_TIMEOUT}s") from None
    # Linux tracks child high-water RSS down the waited process tree; this is
    # exact, unlike sampling /proc. Compile must be the first subprocess.
    rss = resource.getrusage(resource.RUSAGE_CHILDREN).ru_maxrss
    print(f"SQLite AIRcc compile: status={status}; peak RSS={rss} KiB "
          f"(budget {RSS_LIMIT_KIB} KiB); wall={time.monotonic()-start:.2f}s; "
          f"address-space limit={ADDRESS_LIMIT // MIB} MiB", flush=True)
    if status:
        raise RuntimeError(f"AIRcc failed under the {ADDRESS_LIMIT // MIB} MiB "
                           f"address-space cap (status {status})")
    if rss <= 0 or rss > RSS_LIMIT_KIB:
        raise RuntimeError("AIRcc peak RSS is missing or over budget")


def check_reflection(path, work, env):
    if not path.is_file():
        raise RuntimeError("AIRcc produced no requested reflection metadata")
    # Use the same decoder as runtime/debugging consumers, after compile_bounded
    # has recorded the compiler-only high-water RSS.
    source = Path(__file__).resolve().with_name("sqlite_reflection_check.c")
    compiler = source.parents[3]
    checker = work / "sqlite-reflection-check"
    subprocess.run(["cc", "-std=c11", "-O2", "-DAIR_ENABLE_REFLECTION=1",
                    "-I", compiler / "reflection/include", "-I", compiler / "include",
                    source, compiler / "src/reflect.c", "-o", checker],
                   cwd=work, env=env, check=True, timeout=30)
    subprocess.run([checker, path], cwd=work, env=env, preexec_fn=child_limits,
                   check=True, timeout=10)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--aircc", type=Path, required=True, help="Built AIRcc executable")
    parser.add_argument("--sqlite-zip", type=Path, required=True,
                        help="Official sqlite-amalgamation-3460100.zip (SHA-256 pinned)")
    parser.add_argument("--reflection", action="store_true",
                        help="Also request the whole-TU reflection artifact")
    args = parser.parse_args()
    if sys.platform != "linux" or platform.machine() != "x86_64":
        raise RuntimeError("this memory gate requires Linux x86-64")
    if sha256(args.sqlite_zip) != ARCHIVE_SHA256:
        raise RuntimeError("SQLite archive SHA-256 does not match the pinned 3.46.1 source")

    aircc = args.aircc.resolve(strict=True)
    frontend = aircc.with_name("airc23-fe")
    if not os.access(frontend, os.X_OK):
        raise RuntimeError("the AIRcc build must include its sibling native airc23-fe")
    env = {**os.environ, "AIRC23_FE": str(frontend), "LC_ALL": "C"}
    with tempfile.TemporaryDirectory(prefix="aircc-sqlite-memory-") as tmp:
        work = Path(tmp)
        with zipfile.ZipFile(args.sqlite_zip) as archive:
            for name in ("sqlite3.c", "sqlite3.h"):
                (work / name).write_bytes(archive.read(f"{AMALGAMATION}/{name}"))
        obj = work / "sqlite.o"
        reflection = work / "sqlite.air-reflect"
        flags = [f"-freflection={reflection}"] if args.reflection else []
        print(f"SQLite AIRcc reflection: {'enabled' if args.reflection else 'default'}",
              flush=True)
        compile_bounded([aircc, *flags, "-O2", "-std=gnu11", "-D_GNU_SOURCE", "-I", work,
                         "-DSQLITE_THREADSAFE=0", "-DSQLITE_OMIT_LOAD_EXTENSION",
                         "-c", work / "sqlite3.c", "-o", obj], work, env)
        if not obj.is_file() or not obj.stat().st_size:
            raise RuntimeError("AIRcc produced no SQLite object")
        if args.reflection:
            check_reflection(reflection, work, env)
        print(f"SQLite object: {obj.stat().st_size} bytes, SHA-256 {sha256(obj)}", flush=True)

        # The host compiler builds only the small oracle and links the AIR
        # object; SQLite source is never passed to it.
        (work / "smoke.c").write_text(SMOKE, encoding="utf-8")
        subprocess.run(["cc", "smoke.c", "sqlite.o", "-lm", "-o", "smoke"],
                       cwd=work, env=env, check=True, timeout=30)
        result = subprocess.run([work / "smoke"], cwd=work, env=env, text=True,
                                capture_output=True, check=True, timeout=10)
        if result.stdout != "SQLite 3.46.1: sum=42 count=3\n":
            raise RuntimeError(f"unexpected SQLite result: {result.stdout!r}")
        print(result.stdout.strip())


if __name__ == "__main__":
    try:
        main()
    except (OSError, RuntimeError, subprocess.SubprocessError) as exc:
        sys.exit(f"sqlite memory gate: {exc}")
