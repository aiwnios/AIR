#!/usr/bin/env python3
"""Check reproducibility, build-output drift, and sealed rules diagnostics."""
from contextlib import redirect_stderr, redirect_stdout
from io import StringIO
import json
from pathlib import Path
import re
import runpy
import subprocess
import sys
import tempfile


def check(condition, message):
    # PYTHONOPTIMIZE=2 is part of the bootstrap gate.
    if not condition:
        raise RuntimeError(message)


def check_proof_bindings(work, src, run, cli, stable, scratch, reference):
    join = "all_incoming_test(head, condition) as proof"
    first = "require xor_compare_eligible(width, comparison) as domain"
    second = "require compact_xor_compare(domain, key, literal) as adjusted"
    chain = f"{first}\n  {second}"
    multi = ("selected_power_shifts(width, yes, no, "
             "yes_count:shift_amount, no_count:shift_amount)")
    tuple_form = ("selected_power_shifts(width, yes, no) "
                  "as (yes_count, no_count)")
    positives = (
        (first, "require xor_compare_eligible(width, comparison, domain:xor_domain)"),
        (second, "require compact_xor_compare(domain, key, literal, adjusted:xor_adjusted_literal)"),
        (chain, chain.replace("domain", "eligible")),
        (join, "all_incoming_test(head, condition, proof:checked_test)"),
        (join, "all_incoming_test(head, condition)  as  proof"),
        ("follow_empty(via, dest:block)", "follow_empty(via) as dest"),
        ("pow2_exponent(width, factor, exponent:shift_amount)", "pow2_exponent(width, factor) as exponent"),
        ("sum_immediates(width, base, offset, total:immediate)", "sum_immediates(width, base, offset) as total"),
        (multi, tuple_form),
        (multi, tuple_form.replace("(yes_count, no_count)", "( yes_count , no_count )")),
        ("transparent_loop_edges(edge, via, condition, incoming:taken_predecessor, latch:natural_backedge)",
         "transparent_loop_edges(edge, via, condition) as (incoming, latch)"),
    )
    candidate = work / "proof.airrule"
    for i, (old, new) in enumerate(positives):
        check(old in src, f"proof equivalence fixture is stale: {old}")
        candidate.write_text(src.replace(old, new, 1))
        result = (cli if i == 0 else run)(candidate, scratch)
        check(result.returncode == 0, result.stderr)
        check(all((scratch / name).read_bytes() == value for name, value in reference.items()),
              f"proof syntax changed emitted C: {new}")
    candidate.write_text(src.replace(join, "all_incoming_test(head, condition) as outcome", 1)
                         .replace("resolve_test(head, proof)", "resolve_test(head, outcome)", 1))
    result = run(candidate, scratch)
    check(result.returncode == 0, result.stderr)
    check(all((scratch / name).read_bytes() == value for name, value in reference.items()),
          "alpha-renaming a proof changed emitted C")

    negatives = (
        (chain, second, "expected xor_compare_eligible then compact_xor_compare"),
        (chain, first, "expected xor_compare_eligible then compact_xor_compare"),
        (chain, f"{second}\n  {first}", "expected xor_compare_eligible then compact_xor_compare"),
        (chain, chain + f"\n  {first}", "with no other proofs"),
        (second, second.replace("domain, key", "missing, key"), "unbound reference: missing"),
        (second, second.replace("domain, key", "adjusted, key"), "unbound reference: adjusted"),
        (second, second.replace("domain, key", "width, key"), "reference width is not a xor_domain"),
        (second, second.replace("as adjusted", "as domain"), "already-bound or reserved capture: domain"),
        (first, first.replace("as domain", "as key"), "already-bound or reserved capture: key"),
        (first, "require all_incoming_test(width, comparison) as domain", "requires category cfg"),
        (first, first.replace("width, comparison", "comparison, width"), "not a int_type"),
        (join, "all_incoming_test(head, condition) as head", "already-bound or reserved capture: head"),
        (join, "all_incoming_test(head, condition) as result_type", "already-bound or reserved capture: result_type"),
        (join, "all_incoming_test(head, condition, proof:value)", "must declare type checked_test"),
        (join, "all_incoming_test(head, condition, proof:checked_test) as checked", "no in-call output"),
        (join, "all_incoming_test(head) as proof", "takes 2 input reference(s)"),
        (join, "all_incoming_test(head, unknown) as proof", "unbound reference: unknown"),
        (join, "all_incoming_test(head, head) as proof", "reference head is not a value"),
        (join, "all_incoming_test(head:block, condition) as proof", "must not redeclare a type"),
        (join, "all_incoming_test(head, condition) as proof:value", "sealed constructor or predicate"),
        (join, "all_incoming_test(head, condition) as", "sealed constructor or predicate"),
        (join, "all_incoming_test(head, condition) as proof; abort()", "sealed constructor or predicate"),
        (join, "unregistered(head, condition) as proof", "unknown sealed proof: unregistered"),
        (join, "same_value(head, condition) as proof", "requires category expr"),
        (join, "(simplify (bit_xor @1 @1))", "sealed constructor or predicate"),
        (join, "(rule (iadd x y) y)", "sealed constructor or predicate"),
        (join, join + "\n  require all_incoming_test(head, condition) as again",
         "only one require clause"),
        ("require same_value(lhs, rhs)", "require same_value(lhs, rhs) as proof",
         "'as' requires a proof with exactly one output"),
        (multi, tuple_form.replace("no_count", "yes_count"), "already-bound or reserved capture: yes_count"),
        (multi, tuple_form.replace("yes_count", "width"), "already-bound or reserved capture: width"),
        (multi, tuple_form.replace("yes_count", "result_type"), "already-bound or reserved capture: result_type"),
        (multi, tuple_form.replace("no_count", "no_count, other"), "requires 2 output name(s)"),
        (multi, tuple_form.replace("no_count", "no_count:shift_amount"), "sealed constructor or predicate"),
        (multi, tuple_form.replace("no_count", "no_count,"), "sealed constructor or predicate"),
        (multi, tuple_form.replace("no)", "no, extra)"), "takes 3 input reference(s)"),
        (join, "all_incoming_test(head, condition) as (one, two)", "requires 1 output name(s)"),
        ("require same_value(lhs, rhs)", "require same_value(lhs, rhs) as (one, two)",
         "requires 0 output name(s)"),
        ("require transparent_loop_edges(edge, via, condition, incoming:taken_predecessor, latch:natural_backedge)",
         "require transparent_loop_edges(edge, via, condition) as proof",
         "'as' requires a proof with exactly one output"),
        ("compact_truth_shifted_mask(width, count, mask) as shifted_mask",
         "compact_truth_shifted_mask(width, mask, count) as shifted_mask",
         "must prove the matched width, count and mask"),
    )
    for i, (old, new, diagnostic) in enumerate(negatives):
        check(old in src, f"negative proof fixture is stale: {old}")
        candidate.write_text(src.replace(old, new, 1))
        result = (cli if i == 0 else run)(candidate, stable)
        check(result.returncode == 1 and diagnostic in result.stderr,
              f"invalid proof accepted or wrong diagnostic: {new}: {result.stderr}")
        check(all((stable / name).read_bytes() == value for name, value in reference.items()),
              "invalid proof changed previous outputs")
    return len(negatives)


def check_x64_div_roles(cli, rules, bootstrap, built, work, reference):
    drafts = rules.parent / "drafts"
    unsigned = drafts / "x64-registers.airrule"
    signed = drafts / "x64-register-cohort.airrule"
    option = "--x64-div-packets"
    output = "rewrite_x64_div_roles.h"
    expected = (bootstrap.parent / output).read_bytes()
    check((built.parent / output).read_bytes() == expected, "generated x64 roles differ from bootstrap")
    check(all(line in expected for line in (b"AIR_X64_WORD_DIV_LOW_GPR = 0,",
                                           b"AIR_X64_WORD_DIV_HIGH_GPR = 2,",
                                           b"AIR_X64_WORD_DIV_QUOTIENT_GPR = 0",
                                           b"#define AIR_X64_WORD_DIV_FIXED_MASK \\",
                                           b"((1u << AIR_X64_WORD_DIV_LOW_GPR) | (1u << AIR_X64_WORD_DIV_HIGH_GPR))")),
          "missing architectural word-divide roles or allocator mask")
    for args in ((unsigned, signed), (signed, unsigned)):
        p = cli(rules, work, option, *args)
        check(p.returncode == 0, p.stderr)
        check((work / output).read_bytes() == expected, "generated roles depend on packet file order")
        check(all((work / f).read_bytes() == data for f, data in reference.items()),
              "register-role lowering changed one of the original five generated adapters")
    p = cli(rules, bootstrap.parent, "--check", option, unsigned, signed)
    check(p.returncode == 0, p.stderr)

    scratch = work / "variant.airrule"
    source = signed.read_text(encoding="utf-8")
    shift_only = source[:source.index("packet x64_signed_word_quotient")]
    malformed = source.replace("excludes(divisor, rax, rdx)", "excludes(divisor, rax)")
    check(source != malformed, "quotient negative fixture is stale")
    for bad, diagnostic in ((shift_only, "requires both UDIV and SDIV packets"),
                            (malformed, "expected sealed excludes with 3")):
        scratch.write_text(bad)
        p = cli(rules, work, option, unsigned, scratch)
        check(p.returncode == 1 and diagnostic in p.stderr and not p.stdout, p.stderr)
        check((work / output).read_bytes() == expected and
              all((work / f).read_bytes() == data for f, data in reference.items()),
              "invalid register packet modified an existing output")
    p = cli(rules, work, option, unsigned, unsigned)
    check(p.returncode == 1 and "duplicate lowered x64 quotient packet" in p.stderr,
          "duplicate native quotient contract did not fail before generation")


def check_frame_reload_header(cli, rules, bootstrap, built, work, reference):
    drafts = rules.parent / "drafts"
    load = drafts / "private-frame-load-reuse.airrule"
    store = drafts / "private-frame-overwrite.airrule"
    output = "rewrite_frame_reload.h"
    prior = {**reference, "rewrite_x64_div_roles.h": (bootstrap.parent / "rewrite_x64_div_roles.h").read_bytes()}
    expected = (bootstrap.parent / output).read_bytes()
    check((built.parent / output).read_bytes() == expected, "generated cached LOAD search differs from bootstrap")
    check(b"prior_mode == mode && distance <= 16u" in expected and
          b"(width != 4u || (prior_zero_extended && zero_extended))" in expected,
          "cached LOAD predicate dropped exact full mode, inclusive distance, or zext32 control")
    div = ("--x64-div-packets", drafts / "x64-registers.airrule", drafts / "x64-register-cohort.airrule")
    p = cli(rules, work, *div, "--frame-reload-draft", load)
    check(p.returncode == 0, p.stderr)
    check((work / output).read_bytes() == expected, "generated cached LOAD predicate differs")
    check(all((work / f).read_bytes() == data for f, data in prior.items()),
          "frame LOAD lowering changed one of the original six generated adapters")
    p = cli(rules, bootstrap.parent, "--check", *div, "--frame-reload-draft", load)
    check(p.returncode == 0, p.stderr)

    scratch = work / "variant.airrule"
    source = load.read_text(encoding="utf-8")
    swapped = source.replace("copy_later_load(later, earlier, reuse)", "copy_later_load(earlier, later, reuse)")
    check(source != swapped, "cached LOAD negative fixture is stale")
    scratch.write_text(swapped)
    for bad, diagnostic in ((store, "requires the sealed load-to-load recipe"),
                            (scratch, "copy the matched earlier load to the later load")):
        p = cli(rules, work, *div, "--frame-reload-draft", bad)
        check(p.returncode == 1 and diagnostic in p.stderr and not p.stdout, p.stderr)
        check((work / output).read_bytes() == expected and
              all((work / f).read_bytes() == data for f, data in prior.items()),
              "invalid memory source modified an existing output")


def check_grammar_extensions(module, cli, work, src, reference):
    """Cover capture repetition, ordered alternatives, and their diagnostics."""
    term, error = module["term"], module["RuleError"]
    captures, arg = module["Captures"], module["Arg"]
    rejected = 0
    work.mkdir(parents=True, exist_ok=True)

    check(term("jump(src:block, xs*:value)", 1).spelling() == "jump(src:block, xs*:value)",
          "repeated capture spelling is not canonical")
    check(term("f(a?:value, b+:block)", 1).args[1].repeat == "one_or_more",
          "one-or-more capture lost its marker")
    for bad, diagnostic in (
        ("f(a?:value, b:block)", "required after optional"),
        ("f(a+:value, b:block)", "must be the last argument"),
        ("f(a*:value, b:block)", "must be the last argument"),
        ("f(a:value, b:)", "invalid typed capture"),
        ("f(a::value)", "invalid typed capture"),
    ):
        try:
            term(bad, 3)
        except error as e:
            check(diagnostic in str(e), f"wrong capture diagnostic for {bad}: {e}")
            rejected += 1
        else:
            raise RuntimeError(f"malformed capture accepted: {bad}")

    table = captures()
    table.bind(arg("xs", "value", "zero_or_more"), "value", 1)
    check(table.ref(arg("xs", None), "value", 2) == "xs" and
          table.repeats["xs"] == "zero_or_more",
          "repeated capture is not referenceable as its element type")
    # A constructor another lane adds before this inventory knows it is
    # reported as unclassified, never as a dead rule.
    future = module["Rule"]("future_rule", 1, "expr", term("future_op(width:int_type)", 1),
                            (), term("zero(width)", 2))
    future_item = module["coverage_item"](future)
    check(future_item["unclassified"] == ["future_op"] and future_item["symbols"] == [],
          "unknown constructor was not reported as unclassified")
    future_summary = module["coverage_summary"]([future_item], {}, ())
    check(future_summary["dead_rules"] == [] and
          future_summary["unclassified_rules"] == ["future_rule"],
          "unclassified rule was reported as dead")
    # A live rule must contribute a C symbol; pending is the only way to have
    # no output, so a live-without-symbol item is a generator error.
    try:
        module["coverage_summary"]([dict(future_item, status="live")], {}, ())
    except module["RuleError"] as exc:
        check("emit no C symbol" in str(exc), "wrong live-without-symbol diagnostic")
    else:
        raise RuntimeError("live rule without a generated symbol was accepted")
    arm = module["Arm"](term("jump(src:block, xs*:value)", 1), (),
                        term("jump_or_next(src, xs)", 2))
    described = module["describe_arm"](arm)
    check(described["match"]["outputs"][1] ==
          {"name": "xs", "type": "value", "repeat": "zero_or_more"} and
          described["rewrite"]["inputs"][1] ==
          {"name": "xs", "type": "value", "from_proof": None},
          "inspector lost a repeated capture or its element binding")
    for bad_arg, kind, diagnostic in (
        (arg("x", "vaule"), "value", "did you mean 'value'"),
        (arg("x", "block"), "value", "must declare type value"),
        (arg("xs", None), "block", "not a block"),
    ):
        try:
            if bad_arg.kind is None:
                table.ref(bad_arg, kind, 4)
            else:
                table.bind(bad_arg, kind, 4)
        except error as e:
            check(diagnostic in str(e), f"wrong kind diagnostic: {e}")
            rejected += 1
        else:
            raise RuntimeError(f"bad capture accepted: {bad_arg} {kind}")

    # Two fixed identities become one ordered rule. Their committed switch
    # bodies are identical, so the generator emits one fallthrough group and
    # every other generated byte stays the same.
    add = ("rule add_with_zero_rhs\n"
           "  match expr| add_rhs(width:int_type, lhs:value, rhs:immediate)\n"
           "  require rhs_is_zero(width, lhs, rhs)\n"
           "  rewrite expr| keep_lhs(width, lhs)\n"
           "end\n\n")
    sub = ("rule sub_with_zero_rhs\n"
           "  match expr| sub_rhs(width:int_type, lhs:value, rhs:immediate)\n"
           "  require rhs_is_zero(width, lhs, rhs)\n"
           "  rewrite expr| keep_lhs(width, lhs)\n"
           "end")
    merged = ("rule add_with_zero_rhs\n"
              "  match expr| add_rhs(width:int_type, lhs:value, rhs:immediate)\n"
              "  require rhs_is_zero(width, lhs, rhs)\n"
              "  rewrite expr| keep_lhs(width, lhs)\n"
              "  alt\n"
              "  match expr| sub_rhs(width:int_type, lhs:value, rhs:immediate)\n"
              "  require rhs_is_zero(width, lhs, rhs)\n"
              "  rewrite expr| keep_lhs(width, lhs)\n"
              "end")
    check(add + sub in src, "ordered-alternative fixture is stale")
    candidate = work / "alternatives.airrule"
    candidate.write_text(src.replace(add + sub, merged, 1))
    scratch = work / "alternatives-out"
    result = cli(candidate, scratch)
    check(result.returncode == 0, result.stderr)
    deduplicated = reference["rewrite_expr.inc"].replace(
        b"case AIR_ADD: air_rule_hit(AIR_RULE_STAT_add_with_zero_rhs); return AIR_RHS_LHS;\n"
        b"case AIR_SUB: air_rule_hit(AIR_RULE_STAT_sub_with_zero_rhs); return AIR_RHS_LHS;",
        b"case AIR_ADD:\ncase AIR_SUB: air_rule_hit(AIR_RULE_STAT_add_with_zero_rhs); return AIR_RHS_LHS;")
    check(deduplicated != reference["rewrite_expr.inc"], "dedup fixture no longer merges")
    merged_stats = reference["rewrite_stats.h"].replace(
        b"  AIR_RULE_STAT_sub_with_zero_rhs,\n", b"")
    check(merged_stats != reference["rewrite_stats.h"], "stats fixture no longer merges")
    for name, content in reference.items():
        expected = {"rewrite_expr.inc": deduplicated,
                    "rewrite_stats.h": merged_stats}.get(name, content)
        check((scratch / name).read_bytes() == expected,
              f"ordered alternative changed unrelated output: {name}")

    inspected = cli(candidate, "--inspect", "add_with_zero_rhs")
    check(inspected.returncode == 0, inspected.stderr)
    described = json.loads(inspected.stdout)["rules"][0]
    check(described["match"]["constructor"] == "add_rhs" and
          [arm["match"]["constructor"] for arm in described["alternatives"]] == ["sub_rhs"] and
          described["alternatives"][0]["rewrite"]["constructor"] == "keep_lhs",
          "inspector did not describe the ordered alternative")
    untouched = cli(candidate, "--inspect", "cancel_self_xor")
    check(untouched.returncode == 0 and
          "alternatives" not in json.loads(untouched.stdout)["rules"][0],
          "single-arm rule grew an alternatives field")

    # The terminal-return adapter matches once, then commits an ordered proof
    # chain, so CFG arms with the same match compose into one function.
    start = src.index("rule return_terminal_truth\n")
    stop = src.index("\nend\n", src.index("rule return_terminal_falsehood\n")) + len("\nend\n")
    match_line = ("  match cfg| terminal_branch(source:block, taken:block, "
                  "otherwise:block, truth:value)\n")
    head = "rule return_terminal\n" + match_line
    truth = ("  require boolean_return_arms(source, taken, otherwise, truth, "
             "result:checked_return)\n  rewrite cfg| return_truth(source, result)\n")
    falsehood = ("  require inverted_boolean_return_arms(source, taken, otherwise, truth, "
                 "result:checked_return)\n  rewrite cfg| return_falsehood(source, result)\n")
    check("return_terminal_falsehood" in src[start:stop], "terminal fixture is stale")
    candidate.write_text(src[:start] + head + truth + "  alt\n" + match_line + falsehood +
                         "end" + src[stop:])
    scratch = work / "terminal-out"
    result = cli(candidate, scratch)
    check(result.returncode == 0, result.stderr)
    expected = reference["rewrite_cir_return.h"]
    for old in (b"/* return_terminal_truth: match exactly the proven arm polarity. */",
                b"/* return_terminal_falsehood: match exactly the proven arm polarity. */"):
        check(old in expected, "terminal provenance fixture is stale")
        expected = expected.replace(old, b"/* return_terminal: match exactly the proven arm polarity. */")
    # One composed rule has one matcher counter: both arm hit sites and the
    # stats enum entry use the composed name instead of the two source rules.
    for old, new in ((b"AIR_RULE_STAT_return_terminal_truth", b"AIR_RULE_STAT_return_terminal"),
                     (b"AIR_RULE_STAT_return_terminal_falsehood", b"AIR_RULE_STAT_return_terminal")):
        check(old in expected, "terminal counter fixture is stale")
        expected = expected.replace(old, new)
    stats = reference["rewrite_stats.h"]
    pair = (b"  AIR_RULE_STAT_return_terminal_truth,\n"
            b"  AIR_RULE_STAT_return_terminal_falsehood,\n")
    check(pair in stats, "terminal stats fixture is stale")
    stats = stats.replace(pair, b"  AIR_RULE_STAT_return_terminal,\n")
    for name, content in reference.items():
        want = (expected if name == "rewrite_cir_return.h" else
                stats if name == "rewrite_stats.h" else content)
        check((scratch / name).read_bytes() == want, f"terminal alternative changed {name}")
    emitted = (scratch / "rewrite_cir_return.h").read_bytes()
    check(emitted.index(b"cir_prove_boolean_return_arms(f, facts, &plan, false)") <
          emitted.index(b"cir_prove_boolean_return_arms(f, facts, &plan, true)"),
          "terminal proof chain did not keep arm order")

    candidate.write_text(src[:start] + head + falsehood + "  alt\n" + match_line + truth +
                         "end" + src[stop:])
    result = cli(candidate, scratch)
    check(result.returncode == 0, result.stderr)
    emitted = (scratch / "rewrite_cir_return.h").read_bytes()
    check(emitted.index(b"cir_prove_boolean_return_arms(f, facts, &plan, true)") <
          emitted.index(b"cir_prove_boolean_return_arms(f, facts, &plan, false)"),
          "terminal proof chain did not follow reversed arm order")

    cfg_join = ("rule repeated_test_join\n"
                "  match cfg| repeated_test(head:block, condition:value)\n"
                "  require all_incoming_test(head, condition) as proof\n"
                "  rewrite cfg| resolve_test(head, proof)\n"
                "end")
    cfg_alt = cfg_join[:-len("end")] + (
        "  alt\n"
        "  match cfg| phi_slot_read(head:block, condition:value)\n"
        "  require incoming_edge_operands(head, condition) as operands\n"
        "  rewrite cfg| report_incoming(head, condition, operands)\n"
        "end")

    def last(text, old, new):
        head, _, tail = text.rpartition(old)
        check(head, f"rightmost fixture is stale: {old}")
        return head + new + tail

    rejection_cases = (
        (merged, merged.replace("sub_rhs(width:int_type, lhs:value, rhs:immediate)",
                                "sub_rhs(width:int_type, lhs:value)"),
         "alternative must have the same signature"),
        (merged, merged.replace("match expr| sub_rhs", "match expr| add_rhs"),
         "duplicate fixed identity: AIR_INTEGER_RHS_ZERO_CASES ADD"),
        (merged, merged.replace("match expr| sub_rhs(width:int_type, lhs:value, rhs:immediate)",
                                "match cfg| jump(src:block, via:block)"),
         "alternative category must be expr"),
        (merged, merged.replace("  alt\n", "  alt\n  require same_value(lhs, rhs)\n"),
         "expected match after alt"),
        (merged, merged.replace("rhs:immediate", "lhs:immediate"),
         "already-bound or reserved capture: lhs"),
        (merged, last(merged, "rewrite expr| keep_lhs(width, lhs)",
                      "rewrite expr| keep_lhs(width, guessed)"),
         "unbound reference: guessed"),
        (src, src.replace(cfg_join, cfg_alt, 1),
         "only terminal_branch arms compose"),
        (src, src.replace("via:block", "via?:block", 1),
         "does not accept optional or repeated capture"),
        (src, src.replace("via:block", "via:val", 1),
         "did you mean 'value'"),
    )
    for i, (base, bad_source, diagnostic) in enumerate(rejection_cases):
        check(bad_source != base, f"rejection fixture {i} is stale")
        path = work / f"rejected-{i}.airrule"
        out = work / f"rejected-{i}-out"
        path.write_text(bad_source)
        p = cli(path, out)
        check(p.returncode == 1 and diagnostic in p.stderr,
              f"invalid source accepted or wrong diagnostic: {diagnostic}: {p.stderr}")
        check(not out.exists(), "invalid source created output")
        rejected += 1
    return rejected


def check_coverage_and_explain(cli, work, rules, src, reference):
    """Inventory and explain modes stay deterministic and match emitted C."""
    work.mkdir(parents=True, exist_ok=True)
    first = cli(rules, "--coverage")
    check(first.returncode == 0, first.stderr)
    check(first.stdout == cli(rules, "--coverage").stdout, "coverage is not deterministic")
    catalog = json.loads(first.stdout)
    names = [line.split()[1] for line in src.splitlines() if line.startswith("rule ")]
    check([item["rule"] for item in catalog["rules"]] == names,
          "coverage lost source order or a rule")
    check(catalog["unused_proofs"] == [] and catalog["unused_constructors"] == [] and
          catalog["dead_rules"] == [], "coverage reports a gap in the production catalog")
    emitted = b"".join(reference.values())
    for item in catalog["rules"]:
        check(item["status"] in ("live", "pending") and
              (item["outputs"] or item["unclassified"]),
              f"coverage marked {item['rule']} dead")
        check((item["status"] == "pending") == (not item["outputs"]),
              f"coverage status does not match emitted C for {item['rule']}")
        check(item["symbols"] or item["status"] == "pending",
              f"coverage reported {item['rule']} live without a generated symbol")
        if not item["unclassified"]:
            check(item["consumers"] and item["passes"],
                  f"classified rule {item['rule']} lost its consumer")
        check(all(symbol.encode() in emitted for symbol in item["symbols"]),
              f"coverage invented a symbol for {item['rule']}: {item['symbols']}")

    start = src.index("rule adjust_xor_literal_equality\n")
    stop = src.index("\nend\n", start) + len("\nend\n")
    reduced = work / "coverage-reduced.airrule"
    reduced.write_text(src[:start] + src[stop:])
    p = cli(reduced, "--coverage")
    check(p.returncode == 0, p.stderr)
    reduced_catalog = json.loads(p.stdout)
    check({"xor_compare_eligible", "compact_xor_compare"} <=
          set(reduced_catalog["unused_proofs"]) and
          "xor_literal_compare" in reduced_catalog["unused_constructors"],
          "coverage did not flag proofs/constructors left unused by a removed rule")

    explained = cli(rules, "--explain", "divide_by_selected_powers")
    check(explained.returncode == 0 and not explained.stderr, explained.stderr)
    text = explained.stdout
    check("arm 1: match udiv_selected_literals(" in text and
          "proof 1: selected_power_shifts(" in text and
          "-> yes_count:shift_amount, no_count:shift_amount" in text and
          "emits: rewrite_expr.inc AIR_INTEGER_SELECTED_POWER_SHIFTS" in text and
          "consumer: " in text, "explain lost the arm/proof/symbol chain")
    unknown = cli(rules, "--explain", "unknown_rule")
    check(unknown.returncode == 1 and "unknown rule: unknown_rule" in unknown.stderr,
          "explain accepted an unknown rule")

    store = rules.parent / "drafts/private-frame-overwrite.airrule"
    memory = cli(store, "--coverage")
    check(memory.returncode == 0, memory.stderr)
    memory_catalog = json.loads(memory.stdout)
    check(memory_catalog["rules"][0]["status"] == "inspection-only" and
          memory_catalog["dead_rules"] == [], "memory coverage lost its inspection-only status")
    explained = cli(store, "--explain", "elide_private_frame_overwrite")
    check(explained.returncode == 0 and
          "proof 2: full_unobserved_overwrite(" in explained.stdout and
          "rewrite: nop_earlier_store(" in explained.stdout,
          "memory explain lost the proof chain")
    unknown = cli(store, "--explain", "unknown")
    check(unknown.returncode == 1 and "unknown memory rule: unknown" in unknown.stderr,
          "memory explain accepted an unknown rule")

    cohort = rules.parent / "drafts/x64-register-cohort.airrule"
    registers = cli(cohort, "--coverage")
    check(registers.returncode == 0, registers.stderr)
    register_catalog = json.loads(registers.stdout)
    check(register_catalog["dead_packets"] == ["x64_legacy_variable_shl_word"],
          "register coverage did not flag the inspection-only shift packet")
    explained = cli(cohort, "--explain", "x64_signed_word_quotient")
    check(explained.returncode == 0 and
          "constraint 4: excludes(divisor, rax, rdx)" in explained.stdout and
          "consumer: include/air/x64_layout.h" in explained.stdout,
          "register explain lost constraints or consumer")
    unknown = cli(cohort, "--explain", "unknown")
    check(unknown.returncode == 1 and "unknown register packet: unknown" in unknown.stderr,
          "register explain accepted an unknown packet")


def main():
    generator, rules, bootstrap, built = (Path(arg).resolve() for arg in sys.argv[1:])
    outputs = ("rewrite_expr.inc", "rewrite_cfg.h", "rewrite_cfg_optin.h", "rewrite_cir_copy.h",
               "rewrite_cir_return.h", "rewrite_stats.h", "rewrite_target.h",
               "rewrite_cir_popcount.h")

    # Exercise the actual script under -OO for representative success, error,
    # and --check paths. The exhaustive matrix reuses the loaded CLI entry
    # point to avoid starting and recompiling Python for every mutation. Each
    # call still parses its own argv and the entire source, validates, and
    # compares or writes the real output files.
    module = runpy.run_path(str(generator))
    generator_main = module["main"]

    def cli(src, *args, cwd=None):
        return subprocess.run([sys.executable, "-OO", generator, src, *args],
                              cwd=cwd, capture_output=True, text=True, timeout=15)

    def run(src, dest, *opts):
        argv = [str(arg) for arg in (generator, src, dest, *opts)]
        previous_argv = sys.argv
        stdout, stderr = StringIO(), StringIO()
        try:
            sys.argv = argv
            with redirect_stdout(stdout), redirect_stderr(stderr):
                code = generator_main()
        finally:
            sys.argv = previous_argv
        return subprocess.CompletedProcess(argv, code, stdout.getvalue(), stderr.getvalue())

    def good(call, src, dest, *opts):
        p = call(src, dest, *opts)
        check(p.returncode == 0, p.stderr)

    with tempfile.TemporaryDirectory() as work:
        d = Path(work)
        a, b = d / "a", d / "elsewhere" / "b"
        good(cli, rules, a)
        good(cli, rules, b)
        good(cli, rules, bootstrap.parent, "--check")
        good(cli, rules, built.parent, "--check")
        readonly = d / "validate"
        readonly.mkdir()
        validated = cli(rules, "--validate", cwd=readonly)
        check(validated.returncode == 0 and not validated.stdout and not validated.stderr
              and not list(readonly.iterdir()), "--validate must succeed without writing output")
        reference = {name: (a / name).read_bytes() for name in outputs}
        check_x64_div_roles(cli, rules, bootstrap, built, d / "divide", reference)
        check_frame_reload_header(cli, rules, bootstrap, built, d / "reload", reference)
        for name, content in reference.items():
            check((b / name).read_bytes() == content, f"generation depends on output directory: {name}")
            check((built.parent / name).read_bytes() == content, f"build-tree drift: {name}")
            check((bootstrap.parent / name).read_bytes() == content, f"bootstrap drift: {name}")
            check(str(a).encode() not in content and str(b).encode() not in content, f"emitted absolute path: {name}")
        scalar = reference[outputs[0]]
        xor = scalar.find(b"case AIR_XOR: air_rule_hit")
        sub = scalar.find(b"case AIR_SUB: air_rule_hit")
        check(0 <= sub < xor, "wrong scalar cases or source order")
        equal_cases = scalar.split(b"#if defined(AIR_INTEGER_EQUAL_CASES)\n", 1)[1].split(b"#endif", 1)[0]
        check(equal_cases.count(b"case AIR_XOR:") == equal_cases.count(b"case AIR_SUB:") == 1,
              "same-value dispatch cases must not be duplicated")
        stats = reference[outputs[5]]
        check(b"#define air_rule_hit(rule) ((void)0)" in stats and
              b"AIR_RULE_STAT_cancel_self_xor" in stats and
              b"air_rule_hit(AIR_RULE_STAT_cancel_self_xor);" in equal_cases,
              "per-rule stats registry or scalar matcher instrumentation is missing")
        for section, cases in (
            (b"AIR_INTEGER_ZERO_LHS_CASES",
             {"SHL": "ZERO", "SHR": "ZERO", "SAR": "ZERO", "SUB": "NEG_RHS"}),
            (b"AIR_INTEGER_RHS_ZERO_CASES",
             {**dict.fromkeys(("ADD", "SUB", "OR", "XOR", "SHL", "SHR", "SAR"), "LHS"),
              "MUL": "ZERO", "AND": "ZERO", "UMULHI": "ZERO"}),
            (b"AIR_INTEGER_RHS_ONE_CASES",
             {"MUL": "LHS", "UDIV": "LHS", "SDIV": "LHS",
              "UMOD": "ZERO", "SMOD": "ZERO", "UMULHI": "ZERO"}),
            (b"AIR_INTEGER_RHS_ALL_BITS_CASES", {"AND": "LHS", "OR": "ALL_BITS"}),
        ):
            chunk = scalar.split(b"#if defined(" + section + b")\n", 1)[1].split(b"#endif", 1)[0]
            chunk = re.sub(rb"air_rule_hit\(AIR_RULE_STAT_[a-z0-9_]+\); ", b"", chunk)
            prefix = "AIR_ZERO_LHS_" if b"ZERO_LHS" in section else "AIR_RHS_"
            expected = "".join(f"case AIR_{op}: return {prefix}{result};\n"
                               for op, result in cases.items()).encode()
            if section == b"AIR_INTEGER_RHS_ALL_BITS_CASES":
                expected += (b"case AIR_XOR: return mask == UINT64_MAX ? AIR_RHS_NOT_LHS : AIR_RHS_NO_RULE;\n"
                             b"case AIR_MUL: return mask == UINT64_MAX ? AIR_RHS_NEG_LHS : AIR_RHS_NO_RULE;\n")
            check(chunk == expected, f"dispatch order or semantics changed: {section}")
        check(scalar.count(b"if (shift < width) { air_rule_hit(AIR_RULE_STAT_scale_by_bit); return shift; }") == 1 and
              b"rhs > 1 && (rhs & (rhs - 1)) == 0" in scalar,
              "missing guarded multiply recipe")
        check(scalar.count(b"return ae_fold_bin_typed(AIR_ADD, ty, first, second, result);") == 1,
              "missing guarded nested add")
        marker = b"defined(AIR_INTEGER_XOR_LITERAL_COMPARE)"
        xor_start = scalar.index(marker)
        early = scalar.index(b"cc != AIR_CC_EQ && cc != AIR_CC_NE))\n    return 0;", xor_start)
        domain = scalar.index(b"uint64_t mask = width == 64 ? UINT64_MAX :", early)
        adjust = scalar.index(b"uint64_t bits = (key ^ literal) & mask;", domain)
        write = scalar.index(b"*adjusted = bits;", adjust)
        check(scalar.count(marker) == 1 and
              scalar[:write].rfind(b"if (bits > 2047 && bits < mask - 2047) return 0;") > adjust,
              "two XOR proofs must run in order and both must succeed before the edit")
        target = reference["rewrite_target.h"]
        check(target.count(b"static inline int air_x64_target_") == 5 and
              target.count(b"static inline int air_a64_target_") == 5 and
              target.count(b"static inline int air_rv64_target_") == 4 and
              target.count(b"static inline int air_s390x_target_") == 4 and
              target.count(b"static inline int air_e2k_target_") == 3,
              "target header must hold exactly the sealed per-target decisions")
        check(target.index(b"air_x64_target_x64_add_imm_lea") <
              target.index(b"air_x64_target_x64_sub_imm_lea") <
              target.index(b"air_x64_target_x64_add_reg_lea") <
              target.index(b"air_x64_target_x64_cmp_zero_test") <
              target.index(b"air_x64_target_x64_store_immediate") <
              target.index(b"air_a64_target_a64_shift_imm") <
              target.index(b"air_rv64_target_rv64_shift_imm"),
              "target rules must keep source order")
        check(b"return imm != 0 && (int64_t)imm >= INT32_MIN" in target and
              b"return width == 32 || width == 64;" in target and
              b"return (width <= 2 || value != 0)" in target and
              b"return arm_encode_bitmask(imm, &enc);" in target and
              b"return (int64_t)imm >= -2048 && (int64_t)imm <= 2047;" in target,
              "target decisions lost their sealed domains")
        check(b"air_follow_empty(empty_next, b->target)" in reference[outputs[1]], "missing forwarding fact")
        check(b"b->exit = AIR_NEXT;" in reference[outputs[1]], "missing fallthrough edit")
        loop = reference[outputs[2]]
        normalize = loop.find(b"air_cfg_prepare_transparent_natural_loop(f, &edge, &cfg, &header)")
        incoming = loop.find(b"air_cfg_query_edge(f, &cfg, edge.src, edge.via, &incoming)")
        latch = loop.find(b"air_cfg_query_edge(f, &cfg, edge.via, header, &latch)")
        edit = loop.find(b"air_cfg_commit_checked_loop(f, &edge, &incoming, &latch)")
        check(0 <= normalize < incoming < latch < edit, "loop did not prove both exact edges before retargeting")
        check(b"incoming.kind != AIR_CFG_EDGE_TAKEN" in loop and
              b"latch.kind != AIR_CFG_EDGE_JUMP || !latch.backedge" in loop,
              "loop did not refuse wrong edge kind or missing dominance")
        join_match = loop.find(b"f->block[head].exit!=AIR_JNZ")
        join_proof = loop.find(b"air_cfg_prove_repeated_test")
        join_commit = loop.find(b"air_cfg_commit_repeated_test")
        check(0 <= join_match < join_proof < join_commit and
              b"proof.old_result!=condition" in loop,
              "repeated-test join did not match, prove, and recheck before commit")
        bridge = loop.split(b"#elif defined(AIR_REWRITE_CFG_BRIDGE_BRANCH)\n", 1)[1].split(b"#elif", 1)[0]
        open_graph = bridge.find(b"air_cfg_open_slot_join_graph_mode")
        prove = bridge.find(b"air_cfg_prove_bridge_branch")
        recheck = bridge.find(b"proof.first.to!=via || proof.through.to!=later")
        commit = bridge.find(b"air_cfg_commit_bridge_branch_mode")
        refresh = bridge.find(b"air_liveness_block(f,a,&f->block[later])")
        check(0 <= open_graph < prove < recheck < commit < refresh,
              "bridge must prove and revalidate one exact source arm before editing the later branch")
        check(b"for (" not in bridge and b"while (" not in bridge,
              "bridge adapter must not search for additional candidates")
        phi = loop.find(b"air_match_phi_operands")
        check(phi >= 0 and b"if (!air_cfg_query_phi_operands(f,head,read,out)) return false;" in loop[phi:],
              "PHI matcher did not return sealed edge-bound provenance")
        phi_branch = loop.split(b"#elif defined(AIR_REWRITE_CFG_PHI_BRANCH)\n", 1)[1]
        steps = [phi_branch.find(name) for name in
                 (b"air_cfg_match_phi_test", b"air_cfg_query_phi_operands_for_branch",
                  b"air_cfg_prove_phi_outcomes", b"air_cfg_commit_phi_branch")]
        check(0 <= steps[0] < steps[1] < steps[2] < steps[3],
              "PHI branch must establish ordered proofs before attempting a checked edit")
        copy = reference[outputs[3]]
        match = copy.find(b"cir_match_private_byte_loop")
        proof = copy.find(b"cir_prove_private_byte_copy")
        edit = copy.find(b"cir_commit_private_byte_copy")
        check(0 <= match < proof < edit, "CIR copy did not match, prove, then edit")
        terminal = reference[outputs[4]]
        match = terminal.find(b"cir_match_terminal_branch")
        proof = terminal.find(b"cir_prove_boolean_return_arms")
        edit = terminal.find(b"cir_commit_return_truth")
        check(0 <= match < proof < edit, "CIR terminal return did not match, prove, then edit")
        for polarity in (b"false", b"true"):
            proof = terminal.find(b"cir_prove_boolean_return_arms(f, facts, &plan, " + polarity + b")")
            edit = terminal.find(b"cir_commit_return_truth(f, &plan, " + polarity + b")")
            check(0 <= match < proof < edit, ("terminal polarity was not proven", polarity))

        (b / outputs[0]).write_text("stale\n", encoding="ascii")
        p = cli(rules, b, "--check")
        check(p.returncode != 0 and "stale generated outputs" in p.stderr, "stale-output check accepted drift")
        check((b / outputs[0]).read_text() == "stale\n", "--check rewrote stale output")

        src = rules.read_text()
        proof_negatives = check_proof_bindings(d, src, run, cli, a, b, reference)
        mutations = [
            ("match cfg|", "match arbitrary|", "expected 'match expr|' or 'match cfg|'"),
            ("rewrite cfg|", "rewrite expr|", "rewrite category"),
            ("via:block", "via:value", "must declare type block"),
            ("follow_empty(via, dest:block)", "follow_empty(src, dest:block)", "matched jump's destination"),
            ("follow_empty(via, dest:block)", "follow_empty(via, src:block)", "already-bound"),
            ("jump_or_next(src, dest)", "jump_or_next(src, via)", "proven forwarding result"),
            ("jump_or_next(src, dest)", "jump_or_next(via, dest)", "retarget the matched jump"),
            ("jump_or_next(src, dest)", "delete_block(src, dest)", "sealed jump_or_next"),
            ("jump_or_next(src, dest)", "jump_or_next(src, dest:block)", "must not redeclare"),
            ("rule forward_empty_jump", "rule natural_taken_bypass", "duplicate rule"),
            ("edge:edge", "edge:block", "must declare type edge"),
            ("condition:value", "condition:block", "must declare type value"),
            ("transparent_loop_edges(edge, via, condition", "transparent_loop_edges(src, via, condition",
             "not a edge"),
            ("transparent_loop_edges(edge, via, condition", "transparent_loop_edges(edge, src, condition",
             "named taken edge"),
            ("incoming:taken_predecessor", "incoming:edge", "must declare type taken_predecessor"),
            ("latch:natural_backedge", "latch:block", "must declare type natural_backedge"),
            ("latch:natural_backedge", "incoming:natural_backedge", "already-bound"),
            ("retarget_loop(edge, incoming, latch)", "retarget_loop(edge, latch, incoming)",
             "not a taken_predecessor"),
            ("retarget_loop(edge, incoming, latch)", "retarget_loop(src, incoming, latch)", "not a edge"),
            ("retarget_loop(edge, incoming, latch)", "retarget_loop(edge, incoming, guessed)",
             "unbound reference"),
            ("retarget_loop(edge, incoming, latch)", "retarget_loop(edge, incoming, via)",
             "not a natural_backedge"),
            ("retarget_loop(edge, incoming, latch)", "retarget(edge, via)", "sealed retarget_loop"),
            ("repeated_test(head:block, condition:value)", "repeated_test(head:block, condition:block)",
             "must declare type value"),
            ("resolve_test(head, proof)", "resolve_test(head, condition)", "not a checked_test"),
            ("resolve_test(head, proof)", "resolve_test(head, invented)", "unbound reference"),
            ("resolve_test(head, proof)", "delete_block(head, proof)", "sealed resolve_test"),
            ("arm:branch_arm", "arm:edge", "must declare type branch_arm"),
            ("single_entry_bridge(source, arm, via, later) as proof",
             "single_entry_bridge(via, arm, source, later) as proof", "exact matched source"),
            ("single_entry_bridge(source, arm, via, later) as proof",
             "single_entry_bridge(source, via, via, later) as proof", "not a branch_arm"),
            ("single_entry_bridge(source, arm, via, later) as proof",
             "single_entry_bridge(source, arm, via, later) as later", "already-bound"),
            ("resolve_bridge(later, proof)", "resolve_bridge(via, proof)", "resolve only the later branch"),
            ("resolve_bridge(later, proof)", "resolve_bridge(later, via)", "not a checked_bridge"),
            ("resolve_bridge(later, proof)", "delete_block(later, proof)", "sealed resolve_bridge"),
            ("phi_slot_read(head:block, read:value)", "phi_slot_read(head:block, read:block)",
             "must declare type value"),
            ("incoming_edge_operands(head, read) as operands",
             "incoming_edge_operands(head, read) as read", "already-bound"),
            ("report_incoming(head, read, operands)", "report_incoming(head, read, read)",
             "not a checked_operands"),
            ("report_incoming(head, read, operands)", "mutate_phi(head, read, operands)",
             "sealed report_incoming"),
            ("all_phi_outcomes(operands, bound, predicate) as proof",
             "all_phi_outcomes(operands, predicate, bound) as proof", "matched comparison"),
            ("all_phi_outcomes(operands, bound, predicate) as proof",
             "all_phi_outcomes(read, bound, predicate) as proof", "not a checked_operands"),
            ("resolve_phi_branch(head, proof)", "resolve_phi_branch(head, operands)",
             "not a checked_phi_branch"),
            ("resolve_phi_branch(head, proof)", "replace_phi_operand(head, proof)",
             "sealed resolve_phi_branch"),
            ("dst:local", "dst:value", "must declare type local"),
            ("private_copy(head, src, dst, index, range:copy_range)",
             "private_copy(head, dst, src, index, range:copy_range)", "matched source"),
            ("private_copy(head, src, dst, index, range:copy_range)",
             "private_copy(head, src, dst, index, range:block)", "must declare type copy_range"),
            ("private_popcount(head, word, count, loop:checked_popcount)",
             "private_popcount(head, count, word, loop:checked_popcount)", "matched head, word and count"),
            ("private_popcount(head, word, count, loop:checked_popcount)",
             "private_popcount(head, word, count, loop:block)", "must declare type checked_popcount"),
            ("bulk_copy(head, range)", "bulk_copy(head, src)", "not a copy_range"),
            ("bulk_copy(head, range)", "bulk_copy(dst, range)", "not a block"),
            ("terminal_branch(source:block, taken:block, otherwise:block, truth:value)",
             "terminal_branch(source:block, taken:block, otherwise:block, truth:block)",
             "must declare type value"),
            ("boolean_return_arms(source, taken, otherwise, truth, result:checked_return)",
             "boolean_return_arms(source, otherwise, taken, truth, result:checked_return)",
             "ordered arms"),
            ("boolean_return_arms(source, taken, otherwise, truth, result:checked_return)",
             "boolean_return_arms(source, taken, otherwise, truth, result:value)",
             "must declare type checked_return"),
            ("return_truth(source, result)", "return_truth(taken, result)", "matched source"),
            ("return_truth(source, result)", "return_truth(source, truth)", "not a checked_return"),
            ("return_falsehood(source, result)", "return_truth(source, result)",
             "sealed return_falsehood"),
            ("return_falsehood(source, result)", "return_falsehood(otherwise, result)",
             "matched source"),
            ("inverted_boolean_return_arms(source, taken, otherwise, truth, result:checked_return)",
             "inverted_boolean_return_arms(source, otherwise, taken, truth, result:checked_return)",
             "ordered arms"),
            ("inverted_boolean_return_arms(source, taken, otherwise, truth, result:checked_return)",
             "boolean_return_arms(source, taken, otherwise, truth, result:checked_return)",
             "sealed return_truth"),
            ("compact_shifted_mask(width, comparison, count, mask, literal, shifted_mask:immediate, shifted_literal:immediate)",
             "compact_shifted_mask(width, comparison, count, literal, mask, shifted_mask:immediate, shifted_literal:immediate)",
             "must prove the matched width, predicate and ordered literals"),
            ("compare_shifted_mask(width, comparison, operand, shifted_mask, shifted_literal)",
             "compare_shifted_mask(width, comparison, operand, shifted_literal, shifted_mask)",
             "must preserve width, predicate, operand and both proven literals"),
            ("zero32_bit_shift(width, comparison, origin_bytes, mask, zero)",
             "zero32_bit_shift(width, comparison, mask, origin_bytes, zero)",
             "must prove the matched width, predicate and narrow origin"),
            ("shift_right(width, operand, count)",
             "shift_right(width, operand, origin_bytes)",
             "not a shift_amount"),
            ("shift_right(width, operand, count)",
             "shift_right(width, count, operand)",
             "not a value"),
            ("top_bit_zero_predicate(width, comparison, mask, zero)",
             "top_bit_zero_predicate(width, comparison, zero, mask)",
             "must prove the matched width, predicate and literals"),
            ("signed_compare_zero(width, normalized, operand, zero)",
             "signed_compare_zero(width, comparison, operand, zero)",
             "must preserve the matched width, proven predicate, operand and zero"),
            ("signed_compare_zero(width, normalized, operand, zero)",
             "signed_compare_zero(width, normalized, operand, mask)",
             "must preserve the matched width, proven predicate, operand and zero"),
            ("one_hot_compare_predicate(width, comparison, mask, literal, normalized:predicate)",
             "one_hot_compare_predicate(width, comparison, literal, mask, normalized:predicate)",
             "must prove the matched width, predicate and literals"),
            ("compare_masked_zero(width, normalized, masked)",
             "compare_masked_zero(width, comparison, masked)",
             "must preserve width, the proven predicate and the masked value"),
            ("selected_power_shifts(width, yes, no, yes_count:shift_amount, no_count:shift_amount)",
             "selected_power_shifts(width, no, yes, yes_count:shift_amount, no_count:shift_amount)",
             "must prove the matched width and ordered arms"),
            ("shift_right_selected(width, dividend, truth, yes_count, no_count)",
             "shift_right_selected(width, dividend, truth, no_count, yes_count)",
             "must preserve width, dividend, truth and proven arm order"),
            ("compact_mask_difference(width, lhs_mask, rhs_mask)",
             "compact_mask_difference(width, rhs_mask, lhs_mask)",
             "must prove the matched width and both ordered masks"),
            ("compact_mask_difference(width, lhs_mask, rhs_mask)",
             "compact_mask_union(width, lhs_mask, rhs_mask)",
             "expected sealed compact_mask_difference"),
            ("compact_mask_union(width, lhs_mask, rhs_mask)",
             "compact_mask_union(width, rhs_mask, lhs_mask)",
             "must prove the matched width and both ordered masks"),
            ("and_immediate(width, operand, combined)", "and_immediate(width, operand, lhs_mask)",
             "must use the matched word and the proven union"),
            ("covers_word(width, keep, forced)", "covers_word(width, forced, keep)",
             "must prove the matched width and both ordered masks"),
            ("or_immediate(width, operand, forced)", "or_immediate(width, operand, keep)",
             "must preserve width, operand and the outer literal"),
            ("merge_compact_masks(width, lhs_mask, lhs_value, rhs_mask, rhs_value, mask:immediate, expected:immediate)",
             "merge_compact_masks(width, rhs_mask, lhs_value, lhs_mask, rhs_value, mask:immediate, expected:immediate)",
             "must prove both ordered masks"),
            ("masked_equal(width, operand, mask, expected)",
             "masked_equal(width, operand, expected, mask)",
             "must preserve width, operand and the proven mask and value"),
            ("comparison:predicate", "comparison:immediate", "must declare type predicate"),
            ("compact_xor_compare(domain, key, literal) as adjusted",
             "compact_xor_compare(domain, literal, key) as adjusted",
             "must use the proven domain and both matched literals"),
            ("compare_immediate(width, comparison, operand, adjusted)",
             "compare_immediate(width, comparison, operand, literal)",
             "not a xor_adjusted_literal"),
            ("match expr| sub", "match cfg| sub", "rewrite category must be cfg"),
            ("rewrite expr| zero", "rewrite cfg| zero", "rewrite category must be expr"),
            ("match expr| sub", "match expr| fsub", "unsupported expression constructor"),
            ("xor(width:int_type, lhs:value, rhs:value)",
             "sub(width:int_type, lhs:value, rhs:value)", "duplicate expression recipe: sub"),
            ("sub(width:int_type, lhs:value, rhs:value)",
             "sub(width:int_type, lhs:value)", "sealed sub with 3"),
            ("sub(width:int_type, lhs:value, rhs:value)",
             "sub(width:int_type, lhs:value, lhs:value)", "already-bound"),
            ("sub(width:int_type, lhs:value, rhs:value)",
             "sub(width:int_type, lhs:immediate, rhs:value)", "must declare type value"),
            ("same_value(lhs, rhs)", "same_value(lhs, lhs)", "matched operands"),
            ("same_value(lhs, rhs)", "same_value(lhs, unknown)", "unbound reference"),
            ("same_value(lhs, rhs)", "always_true(lhs, rhs)", "unknown sealed proof: always_true"),
            ("zero(width)", "zero(lhs)", "not a int_type"),
            ("zero(width)", "zero(width:int_type)", "must not redeclare"),
            ("zero(width)", "run_c(width)", "sealed zero"),
            ("mul(width:int_type, operand:value, factor:immediate)",
             "mul(width:int_type, operand:value, factor:value)", "must declare type immediate"),
            ("pow2_exponent(width, factor, exponent:shift_amount)",
             "pow2_exponent(width, factor, exponent:immediate)", "must declare type shift_amount"),
            ("pow2_exponent(width, factor, exponent:shift_amount)",
             "pow2_exponent(width, operand, exponent:shift_amount)", "not a immediate"),
            ("shift_left(width, operand, exponent)", "shift_right(width, operand, exponent)",
             "sealed shift_left"),
            ("shift_left(width, operand, exponent)", "shift_left(width, operand, factor)",
             "not a shift_amount"),
            ("shift_left(width, operand, exponent)", "shift_left(width, operand, guessed)",
             "unbound reference"),
            ("sum_immediates(width, base, offset, total:immediate)",
             "sum_immediates(width, offset, base, total:immediate)", "both ordered immediates"),
            ("sum_immediates(width, base, offset, total:immediate)",
             "sum_immediates(width, base, offset, base:immediate)", "already-bound"),
            ("add_immediate(width, operand, total)", "add_immediate(width, operand, base)",
             "proven sum"),
            ("add_immediate(width, operand, total)", "add_immediate(width, operand, raw_c())",
             "expected a sealed constructor"),
        ]
        rhs = ("rule add_with_zero_rhs\n  match expr| add_rhs(width:int_type, lhs:value, rhs:immediate)\n"
               "  require rhs_is_zero(width, lhs, rhs)\n  rewrite expr| keep_lhs(width, lhs)\nend")
        mutations.extend((
            (rhs, rhs.replace("rhs_is_zero", "rhs_is_one"), "invalid literal or width proof"),
            (rhs, rhs.replace("keep_lhs(width, lhs)", "zero(width)"), "expected sealed keep_lhs"),
            (rhs, rhs.replace("rhs_is_zero(width, lhs, rhs)", "rhs_is_zero(width, rhs, lhs)"),
             "not a value"),
            (rhs, rhs + "\n" + rhs.replace("add_with_zero_rhs", "same_dispatch_again"), "duplicate fixed identity"),
        ))
        unary_rules = (
            ("complement_with_all_bits_rhs", "XOR", "NOT", "bit_not_lhs"),
            ("negate_with_all_bits_rhs", "MUL", "NEG", "negate_lhs"),
        )
        for name, _, _, action in unary_rules:
            start = src.index(f"rule {name}\n")
            stop = src.index("\nend\n", start) + len("\nend\n")
            block = src[start:stop]
            wrong_action = "negate_lhs" if action == "bit_not_lhs" else "bit_not_lhs"
            mutations.extend((
                (block, block.replace(f"{action}(width, lhs)", f"{wrong_action}(width, lhs)"),
                 f"expected sealed {action}"),
                (block, block.replace(f"{action}(width, lhs)", f"{action}(width, rhs)"),
                 "reference rhs is not a value"),
                (block, block.replace("all_bits(width, lhs, rhs)", "one(width, lhs, rhs)"),
                 "invalid literal or width proof" if action == "bit_not_lhs" else "expected sealed keep_lhs"),
                (block, block + "\n" + block.replace(name, name + "_again"), "duplicate fixed identity"),
            ))
        mask_start = src.index("rule mask_compare_to_or\n")
        mask_stop = src.index("\nend\n", mask_start) + len("\nend\n")
        mask_block = src[mask_start:mask_stop]
        mutations.extend((
            (mask_block,
             mask_block.replace("and_mask_compare(word:type,",
                                "and_mask_compare(width:int_type,")
                        .replace("mask_compare_or(word,", "mask_compare_or(width,")
                        .replace("or_mask_compare(word,", "or_mask_compare(width,"),
             "must declare type type"),
            # A type the proof did not prove cannot drive the materializing
            # edit, even when it is a type.
            (mask_block,
             mask_block.replace("or_mask_compare(word,", "or_mask_compare(narrow,"),
             "must preserve word type")))
        mutations.extend((
            ("match target| add_immediate(width:int_type, lhs:value, imm:immediate)",
             "match target| add_immediate(width:int_type, lhs:value, shift:immediate)",
             "add_immediate capture must be imm"),
            ("require lea_immediate(imm)", "require lea_immediate(width)",
             "not a immediate"),
            ("form_lea_displacement(width, lhs, imm)",
             "form_lea_displacement(width, lhs, lhs)", "reference lhs is not a immediate"),
            ("store_immediate_direct(width, value)",
             "store_immediate_direct(width, width)", "must preserve value"),
            ("require zero_immediate(rhs)", "require zero_immediate(lhs)",
             "reference lhs is not a immediate"),
            ("store_immediate_legal(width, value)",
             "store_immediate_legal(value, width)", "store_immediate_legal must prove width"),
            ("rule x64_cmp_zero_test\n", "rule x64_add_imm_lea\n", "duplicate rule: x64_add_imm_lea"),
        ))
        for i, (old, new, diagnostic) in enumerate(mutations):
            check(old in src, f"negative mutation had no input match: {old}")
            bad = d / "bad.airrule"
            bad.write_text(src.replace(old, new, 1))
            p = (cli if i == 0 else run)(bad, a)
            check(p.returncode == 1 and diagnostic in p.stderr, f"invalid rule accepted or wrong diagnostic: {new}: {p.stderr}")
            # Errors leave previously generated files untouched.
            check(all((a / name).read_bytes() == content for name, content in reference.items()),
                  "invalid rule modified the previous outputs")
            if i == 0:
                absent = d / "invalid-output"
                missing = cli(bad, absent)
                check(missing.returncode == 1 and diagnostic in missing.stderr and not absent.exists(),
                      "invalid rule created output in a fresh directory")

        # Removing a rule removes its exact generated recipe, not any other
        # family. Identical captures under another rule name are duplicates.
        def guarded_section(macro):
            # Each standalone scalar recipe occupies one flat #if section.
            # Its end must not depend on neighboring recipes or on EOF.
            guard = f"#if defined({macro})\n".encode()
            check(scalar.count(guard) == 1, f"expected one generated section for {macro}")
            start = scalar.index(guard)
            end = b"\n#endif\n"
            return scalar[start:scalar.index(end, start) + len(end)]

        variants = (
            ("cancel_self_difference", "sub",
             b"/* ISLE: typed zero after the shared same-value guard. */\n"
             b"case AIR_SUB: air_rule_hit(AIR_RULE_STAT_cancel_self_difference); return AIR_EQUAL_ZERO;\n"),
            ("cancel_self_xor", "xor",
             b"/* match.pd: typed zero after the shared same-value guard. */\n"
             b"case AIR_XOR: air_rule_hit(AIR_RULE_STAT_cancel_self_xor); return AIR_EQUAL_ZERO;\n"),
        ) + tuple((name, recipe, guarded_section(macro)) for name, recipe, macro in (
            ("scale_by_bit", "mul", "AIR_INTEGER_MUL_POW2"),
            ("fold_nested_offset", "nested_add", "AIR_INTEGER_ADD_CONST_REASSOC"),
            ("adjust_xor_literal_equality", "xor_literal_compare", "AIR_INTEGER_XOR_LITERAL_COMPARE"),
            ("compatible_mask_equalities", "and_mask_equalities", "AIR_INTEGER_MERGE_MASK_EQUALITIES"),
            ("absorb_covered_mask", "or_masked_word", "AIR_INTEGER_OR_COVERED_MASK"),
            ("combine_common_word_masks", "union_masked_words", "AIR_INTEGER_COMMON_MASK_UNION"),
            ("xor_common_word_masks", "xor_masked_words", "AIR_INTEGER_COMMON_MASK_XOR"),
            ("divide_by_selected_powers", "udiv_selected_literals", "AIR_INTEGER_SELECTED_POWER_SHIFTS"),
            ("normalize_one_hot_equality", "one_hot_literal_compare", "AIR_INTEGER_ONE_HOT_COMPARE"),
            ("move_logical_shift_mask_compare", "logical_shift_mask_compare", "AIR_INTEGER_LOGICAL_SHIFT_MASK_COMPARE"),
            ("move_logical_shift_mask_truth", "truth_masked_shift", "AIR_INTEGER_TRUTH_SHIFT_MASK"),
            ("fold_sign_bit_zero", "masked_zero_compare", "AIR_INTEGER_SIGN_BIT_ZERO_COMPARE"),
            ("fold_zero_extended_bit31", "zero32_mask_compare", "AIR_INTEGER_ZERO32_BIT_SHIFT"),
            ("compare_nar", "compare_nar", "AIR_POSIT_NAR_COMPARE"),
            ("select_bits_by_mask", "bit_select", "AIR_INTEGER_BIT_SELECT_MASK"),
            ("cancel_double_neg", "double_neg", "AIR_INTEGER_DOUBLE_NEG"),
            ("cancel_double_not", "double_not", "AIR_INTEGER_DOUBLE_NOT"),
            ("demorgan_and_to_nor", "demorgan_and", "AIR_INTEGER_DEMORGAN_AND"),
            ("demorgan_or_to_nand", "demorgan_or", "AIR_INTEGER_DEMORGAN_OR"),
            ("drop_redundant_zext", "nested_zext", "AIR_INTEGER_REDUNDANT_ZEXT"),
            ("drop_redundant_sext", "nested_sext", "AIR_INTEGER_REDUNDANT_SEXT"),
            ("hoist_zext_and", "zext_and_pair", "AIR_INTEGER_ZEXT_AND_PAIR"),
            ("hoist_zext_or", "zext_or_pair", "AIR_INTEGER_ZEXT_OR_PAIR"),
            ("hoist_zext_xor", "zext_xor_pair", "AIR_INTEGER_ZEXT_XOR_PAIR"),
            ("hoist_sext_and", "sext_and_pair", "AIR_INTEGER_SEXT_AND_PAIR"),
            ("hoist_sext_or", "sext_or_pair", "AIR_INTEGER_SEXT_OR_PAIR"),
            ("hoist_sext_xor", "sext_xor_pair", "AIR_INTEGER_SEXT_XOR_PAIR"),
            ("zext_of_sext_truncates", "nested_zext_sext", "AIR_INTEGER_TRUNCATING_ZEXT_SEXT"),
            ("sext_of_zext_truncates", "nested_sext_zext", "AIR_INTEGER_TRUNCATING_SEXT_ZEXT"),
            ("drop_boolean_extension", "boolean_ext", "AIR_INTEGER_BOOLEAN_EXT"),
            ("narrow_compare_extensions", "icmp_extension_pair", "AIR_INTEGER_ICMP_EXTENSION_PAIR"),
            ("combine_shl_shl", "nested_shl", "AIR_INTEGER_COMBINE_SHL"),
            ("combine_shr_shr", "nested_shr", "AIR_INTEGER_COMBINE_SHR"),
            ("combine_sar_sar", "nested_sar", "AIR_INTEGER_COMBINE_SAR"),
            ("udiv_pow2_shift", "udiv_pow2", "AIR_INTEGER_UDIV_POW2"),
            ("umod_pow2_mask", "umod_pow2", "AIR_INTEGER_UMOD_POW2"),
            ("fold_self_compare", "self_compare", "AIR_INTEGER_SELF_COMPARE"),
            ("cancel_nested_xor", "nested_xor", "AIR_INTEGER_XOR_RHS_PAIR"),
            ("xor_union_intersection", "or_and_xor", "AIR_INTEGER_UNION_INTERSECTION_PAIR"),
        ))
        variant = d / "variant.airrule"
        for name, recipe, section in variants:
            start = src.index(f"rule {name}\n")
            stop = src.index("\nend\n", start) + len("\nend\n")
            variant.write_text(src[:start] + src[stop:])
            good(run, variant, b)
            check(scalar.count(section) == 1 and (b / outputs[0]).read_bytes() == scalar.replace(section, b""),
                  f"removing {name} did not remove exactly its generated code")
            check((b / outputs[5]).read_bytes() == reference[outputs[5]].replace(
                      f"  AIR_RULE_STAT_{name},\n".encode(), b""),
                  f"removing {name} did not remove exactly its stats entry")
            check(all((b / output).read_bytes() == reference[output]
                      for output in outputs[1:] if output != outputs[5]),
                  "removing a scalar rule changed CFG output")
            variant.write_text(src + "\n" + src[start:stop].replace(f"rule {name}\n", f"rule {name}_again\n"))
            p = run(variant, a)
            check(p.returncode == 1 and f"duplicate expression recipe: {recipe}" in p.stderr,
                  f"duplicate {name} rule accepted")
            check(all((a / output).read_bytes() == content for output, content in reference.items()),
                  f"duplicate {name} rule modified previous outputs")

        for name, opcode, result, _ in unary_rules:
            start = src.index(f"rule {name}\n")
            stop = src.index("\nend\n", start) + len("\nend\n")
            variant.write_text(src[:start] + src[stop:])
            good(run, variant, b)
            line = (f"case AIR_{opcode}: air_rule_hit(AIR_RULE_STAT_{name}); "
                    f"return mask == UINT64_MAX ? "
                    f"AIR_RHS_{result}_LHS : AIR_RHS_NO_RULE;\n").encode()
            check(scalar.count(line) == 1 and (b / outputs[0]).read_bytes() == scalar.replace(line, b""),
                  f"removing {name} changed another generated rule")
            check((b / outputs[5]).read_bytes() == reference[outputs[5]].replace(
                      f"  AIR_RULE_STAT_{name},\n".encode(), b""),
                  f"removing {name} did not remove exactly its stats entry")
            check(all((b / output).read_bytes() == reference[output]
                      for output in outputs[1:] if output != outputs[5]),
                  f"removing {name} changed CFG output")

        # Renaming captures keeps the same generated C in both categories.
        renamed = d / "renamed.airrule"
        renamed_text = (src.replace("src:block", "entry:block")
                           .replace("jump_or_next(src,", "jump_or_next(entry,")
                           .replace("splittable_edge(src,", "splittable_edge(entry,")
                           .replace("insert_edge_block(src,", "insert_edge_block(entry,"))
        # Rename complete identifiers, including terminal arguments and proof
        # results bound with `as`. Never alter a constructor-name substring.
        captures = {"operand": "thing", "factor": "power", "total": "new_total"}
        renamed.write_text(re.sub(r"\b(?:operand|factor|total)\b",
                                  lambda word: captures[word[0]], renamed_text))
        good(run, renamed, b)
        check(all((b / name).read_bytes() == content for name, content in reference.items()),
              "alpha-renaming changed emitted C")

        grammar_negatives = check_grammar_extensions(module, cli, d / "grammar", src, reference)
        check_coverage_and_explain(cli, d / "coverage", rules, src, reference)

    print(f"optimizer rule generation is deterministic; "
          f"{len(mutations) + len(variants) + proof_negatives + grammar_negatives} invalid rules rejected")


if __name__ == "__main__":
    main()
