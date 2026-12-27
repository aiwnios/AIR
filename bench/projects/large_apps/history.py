#!/usr/bin/env python3
"""Replay Git changes through PCRE2, CPython and Valkey using suite.py builds."""
import argparse
import json
import os
import random
import statistics
import subprocess
import time
from pathlib import Path

from driver import HERE, digest, outside, positive, write
from workloads import base_env, fixture_size, load_build, make_git_repo, recv, valkey_server, wire


def builds(apps, memory):
    report = json.loads((memory / "results.json").read_text())
    pcre = report["results"]["pcre2"]
    pin = next(line.split() for line in (HERE.parent / "memory_libs/SOURCES.tsv").read_text().splitlines()
               if line.startswith("pcre2\t"))
    if pcre["commit"] != pin[2]:
        raise ValueError("PCRE2 pin mismatch")
    arms = {}
    for label in ("gcc", "aircc"):
        receipts = {app: load_build(apps / f"{app}-{label}") for app in ("git", "cpython", "valkey")}
        compiler = receipts["git"]["compiler_sha256"]
        for app, b in receipts.items():
            if b["app"] != app or b["opt"] != report["opt"]:
                raise ValueError(f"{app}: wrong application or optimization tier")
            if b["compiler_sha256"] != compiler:
                raise ValueError(f"{label}: different compilers across apps")
        # The memory_libs receipt names the compiler digest binary_sha256.
        matches = [b for b in pcre["builds"] if b["binary_sha256"] == compiler and b["ready"]]
        if len(matches) != 1:
            raise ValueError(f"{label}: need exactly one PCRE2 build from the same compiler")
        lib = matches[0]
        tool = lib.get("upstream_tools", {}).get("pcre2grep", {})
        grep = memory / "pcre2" / lib["key"] / "upstream/pcre2grep"
        if not tool.get("ready") or digest(grep) != tool["binary_sha256"]:
            raise ValueError(f"missing or changed {grep}, build with --upstream")
        bins = {app: b["binary"] for app, b in receipts.items()}
        hashes = {app: b["binary_sha256"] for app, b in receipts.items()}
        arms[label] = dict(compiler_sha256=compiler, binaries=dict(bins, pcre2=str(grep)),
                           sha256=dict(hashes, pcre2=tool["binary_sha256"]))
    if arms["gcc"]["compiler_sha256"] == arms["aircc"]["compiler_sha256"]:
        raise ValueError("identical reference and candidate compilers")
    return arms, report["opt"], pcre["commit"]


def batches(snapshot):
    # Negative scores make rank 0 the most changed row. Equal scores sort by key.
    rows = [line.split() for line in snapshot.read_bytes().splitlines()]
    for reading in (False, True):
        for start in range(0, len(rows), 128):
            requests = bytearray()
            replies = bytearray()
            for rank, (key, value, count) in enumerate(rows[start:start+128], start):
                if reading:
                    requests += wire((b"HGET", b"values", key))
                    requests += wire((b"ZRANK", b"changes", key))
                    replies += b"$%d\r\n%s\r\n:%d\r\n" % (len(value), value, rank)
                else:
                    requests += wire((b"HSET", b"values", key, value))
                    requests += wire((b"ZADD", b"changes", b"-" + count, key))
                    replies += b":1\r\n:1\r\n"
            yield bytes(requests), bytes(replies)


def index(binary, env, packets):
    with valkey_server(binary, env) as (sock, proc, _), sock.makefile("rb") as stream:
        sock.sendall(wire((b"INFO", b"memory")))
        if b"mem_allocator:libc" not in recv(stream):
            raise ValueError("Valkey allocator mismatch")
        start = time.perf_counter()
        for i, (requests, expected) in enumerate(packets):
            sock.sendall(requests)
            if stream.read(len(expected)) != expected:
                raise ValueError(f"Valkey reply mismatch in batch {i}")
        seconds = time.perf_counter() - start
        sock.sendall(wire((b"SHUTDOWN", b"NOSAVE")))
        if proc.wait(timeout=10):
            raise RuntimeError("Valkey shutdown failed")
    return seconds


def run(args):
    apps = outside(args.apps)
    memory = outside(args.memory)
    arms, opt, commit = builds(apps, memory)
    if args.baseline_apps:
        old, old_opt, old_commit = builds(outside(args.baseline_apps), outside(args.baseline_memory))
        if (opt, commit) != (old_opt, old_commit):
            raise ValueError("baseline optimization tier or PCRE2 pin mismatch")
        if old["aircc"]["compiler_sha256"] in {arm["compiler_sha256"] for arm in arms.values()}:
            raise ValueError("baseline must use a distinct AIR compiler")
        arms["baseline"] = old["aircc"]
    labels = list(arms)
    labels.insert(1, "gcc-repeat")
    os.sched_setaffinity(0, {args.cpu})
    out = outside(args.out)
    out.mkdir(parents=True)
    (out / "home").mkdir()
    env = base_env(out / "home")
    repo, _, fixture = make_git_repo(arms["gcc"]["binaries"]["git"], out, args.scale, env)
    _, files, rows = fixture_size(args.scale)
    stages = {
        "git": ["log", "--reverse", "--root", "--pretty=format:", "--no-color",
                "--no-renames", "--no-ext-diff", "-p", "-U0", "main"],
        "pcre2": ["--output=$1 $2 $3 $4", "^([+-])row=([0-9]{3}) key=([0-9]{3}) value=([0-9]{5})$"],
        "cpython": ["-B", "-S", str(HERE / "replay.py"), str(files), str(rows)],
    }
    oracle = {}
    packets = []
    result = out / "results.json"
    report = dict(arms=arms, opt=opt, pcre2_commit=commit, fixture=fixture, cpu=args.cpu,
                  stages=stages, scale=args.scale, rounds=args.rounds, rows=files*rows,
                  harness={p: digest(HERE / p) for p in ("history.py", "replay.py", "workloads.py", "driver.py")},
                  oracle=oracle, samples=[], status="running")

    def sample(label):
        bins = arms["gcc" if label == "gcc-repeat" else label]["binaries"]
        wall = {}
        source = Path(os.devnull)
        for stage, argv in stages.items():
            dest = out / (stage + ".out")
            with source.open("rb") as inp, dest.open("wb") as output:
                start = time.perf_counter()
                # Wait on the diagnostic pipe, avoiding timed waitpid polling
                # that can round short subprocess measurements up by milliseconds.
                proc = subprocess.run([bins[stage], *argv], cwd=repo, env=env, stdin=inp,
                                      stdout=output, stderr=subprocess.PIPE, timeout=300)
                wall[stage] = time.perf_counter() - start
                if proc.returncode:
                    raise RuntimeError(f"{stage} exit {proc.returncode}: {proc.stderr[:500]!r}")
            checksum = digest(dest)
            if not dest.stat().st_size or checksum != oracle.setdefault(stage, checksum):
                raise ValueError(f"{label} {stage} output mismatch: {checksum}")
            source = dest
        # Construct the client traffic once, only replay after an exact snapshot match.
        if not packets:
            packets.extend(batches(source))
        wall["valkey"] = index(bins["valkey"], env, packets)
        wall["sum"] = sum(wall.values())
        return wall

    try:
        write(result, report)
        for label in arms:
            sample(label)
        rng = random.Random(47937)
        for rnd in range(args.rounds):
            order = labels.copy()
            rng.shuffle(order)
            for label in order:
                report["samples"].append(dict(round=rnd, arm=label, wall_s=sample(label)))
                write(result, report)
        summary = {}
        for stage in (*stages, "valkey", "sum"):
            values = {k: [r["wall_s"][stage] for r in report["samples"] if r["arm"] == k]
                      for k in labels}
            summary[stage] = dict(
                median_s={k: statistics.median(v) for k, v in values.items()},
                paired_ratio={k: statistics.median(b/a for a, b in zip(values["gcc"], values[k]))
                              for k in labels if k != "gcc"})
            if "baseline" in values:
                summary[stage]["aircc_over_baseline"] = statistics.median(
                    new / old for new, old in zip(values["aircc"], values["baseline"]))
        report.update(status="ok", summary=summary)
    except (OSError, ValueError, RuntimeError, subprocess.SubprocessError) as error:
        report.update(status="failed", error=str(error))
        raise
    finally:
        write(result, report)
    print(json.dumps(summary, indent=2))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("apps", "memory", "out"):
        parser.add_argument("--" + name, type=Path, required=True)
    parser.add_argument("--baseline-apps", type=Path, help="previous large_apps build directory")
    parser.add_argument("--baseline-memory", type=Path, help="previous memory_libs build directory")
    parser.add_argument("--cpu", type=int, default=min(os.sched_getaffinity(0)))
    parser.add_argument("--scale", choices=("smoke", "full"), default="smoke")
    parser.add_argument("--rounds", type=positive, default=5)
    args = parser.parse_args()
    if bool(args.baseline_apps) != bool(args.baseline_memory):
        parser.error("--baseline-apps and --baseline-memory must be used together")
    run(args)
