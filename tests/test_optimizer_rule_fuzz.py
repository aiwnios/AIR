#!/usr/bin/env python3
"""Bounded robustness fuzzer for the AIRRules generator.

Mutates the canonical .airrule source (and drafts) and requires every input to
end in either a parsed rule set or a clean RuleError diagnostic.  Any other
exception, or a single input taking unreasonably long, is a finding and the
exact reproducer is written next to the corpus.

Usage:
  python3 tests/test_optimizer_rule_fuzz.py [--iterations N] [--seed N]
                                            [--rules FILE] [--stop-on-finding]
No libFuzzer is used: the generator is Python and the bounded mutator is
deterministic, so the same seed reproduces the same sequence.
"""
import argparse
import importlib.util
import random
import signal
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
GENERATOR = ROOT / "tools/gen_optimizer_rules.py"


def load_generator():
    spec = importlib.util.spec_from_file_location("gen_optimizer_rules", GENERATOR)
    module = importlib.util.module_from_spec(spec)
    sys.modules["gen_optimizer_rules"] = module
    spec.loader.exec_module(module)
    return module


class SlowInput(TimeoutError):
    pass


def _alarm(_signum, _frame):
    raise SlowInput("input exceeded the per-run time budget")


def mutate(rng, text):
    lines = text.splitlines(keepends=True)
    for _ in range(1 + rng.randrange(6)):
        choice = rng.randrange(6)
        if choice == 0 and lines:  # delete a line
            del lines[rng.randrange(len(lines))]
        elif choice == 1 and lines:  # duplicate a line
            at = rng.randrange(len(lines))
            lines.insert(at, lines[at])
        elif choice == 2 and lines:  # swap two lines
            a, b = rng.randrange(len(lines)), rng.randrange(len(lines))
            lines[a], lines[b] = lines[b], lines[a]
        elif choice == 3 and lines:  # mutate a character
            at = rng.randrange(len(lines))
            line = lines[at]
            if line:
                pos = rng.randrange(len(line))
                lines[at] = line[:pos] + rng.choice("{}()[]|,;:?#*+-/_ abcXYZ019") + line[pos + 1:]
        elif choice == 4:  # insert a structural junk line
            lines.insert(rng.randrange(len(lines) + 1),
                         rng.choice(["match expr| xor\n", "rewrite\n", "end\n",
                                     "require xor_compare\n", "\x00\xff\n", "#\n"]))
        elif lines:  # truncate
            del lines[rng.randrange(len(lines)):]
    return "".join(lines)


def run_one(gen, text, budget):
    """Return None when clean, else a short classification string."""
    signal.setitimer(signal.ITIMER_REAL, budget)
    try:
        rows = gen.source_rows(text)
        if not rows:
            return None
        draft = rows[0][1].split()[0] if rows else None
        if draft in ("register_rules", "memory_rules"):
            return None  # separate catalogs, not the parse path under test
        rules = gen.parse(rows)
        gen.compile_rules(rules)
        return None
    except gen.RuleError:
        return None
    except SlowInput:
        return "slow"
    except Exception as exc:  # noqa: BLE001 - the point is to classify anything else
        return f"{type(exc).__name__}: {exc}"
    finally:
        signal.setitimer(signal.ITIMER_REAL, 0)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--iterations", type=int, default=3000)
    parser.add_argument("--seed", type=int, default=1221)
    parser.add_argument("--rules", type=Path, default=ROOT / "src/rules/optimizer.airrule")
    parser.add_argument("--budget", type=float, default=5.0, help="seconds per input")
    parser.add_argument("--stop-on-finding", action="store_true")
    parser.add_argument("--out", type=Path, default=None)
    args = parser.parse_args()

    gen = load_generator()
    seeds = [args.rules] + sorted((ROOT / "src/rules/drafts").glob("*.airrule"))
    corpus = [(path.name, path.read_text(encoding="utf-8", errors="surrogateescape"))
              for path in seeds if path.is_file()]
    if not corpus:
        sys.exit(f"no rule sources under {args.rules}")

    signal.signal(signal.SIGALRM, _alarm)
    rng = random.Random(args.seed)
    out = args.out or (ROOT.parent / "build-rule-fuzz")
    runs = clean = 0
    findings = []
    started = time.monotonic()
    for _ in range(args.iterations):
        name, source = corpus[rng.randrange(len(corpus))]
        text = mutate(rng, source)
        runs += 1
        verdict = run_one(gen, text, args.budget)
        if verdict is None:
            clean += 1
            continue
        findings.append(verdict)
        out.mkdir(parents=True, exist_ok=True)
        repro = out / f"rule-fuzz-{runs:06d}.airrule"
        repro.write_text(text, encoding="utf-8", errors="surrogateescape")
        print(f"FINDING {verdict} from {name} -> {repro}", flush=True)
        if args.stop_on_finding:
            break
    elapsed = time.monotonic() - started
    print(f"AIRRULE_FUZZ runs={runs} clean={clean} findings={len(findings)} "
          f"seed={args.seed} elapsed={elapsed:.1f}s")
    if findings:
        for verdict in findings[:10]:
            print(f"  {verdict}")
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
