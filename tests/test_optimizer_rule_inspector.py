#!/usr/bin/env python3
"""Exercise the validated, read-only AIRRules catalog on production rules."""
import contextlib
import io
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
import gen_optimizer_rules
from gen_optimizer_rules import MAX_RULE_SOURCE


def check(condition, message):
    if not condition:
        raise RuntimeError(message)


def check_mutations(source, mutations, cwd, copy, inspect_name, run, label):
    """Check both entry modes for every mutation; start fresh CLI processes
    for the first of each family and validate/inspect the rest in-process."""
    for index, (old, new, diagnostic) in enumerate(mutations):
        check(old in source, f"stale {label} negative: {old}")
        copy.write_text(source.replace(old, new, 1))
        for mode in (("--validate",), ("--inspect", inspect_name)):
            result = run(cwd, copy, *mode, cli=(index == 0))
            check(result.returncode == 1 and not result.stdout and diagnostic in result.stderr,
                  f"bad {label} leaked or diagnostic changed for {new}: {result.stderr!r}")


def run_in_process(generator, cwd, path, args):
    """Exercise the same argparse and generator main as the executable.

    Each call reads and validates the whole source under both modes, but need
    not import Python, dataclasses, and the recipe tables afresh. Restore the
    process settings even on failure. Cross-seed/path checks and CLI smoke
    always go through real subprocesses.
    """
    check(Path(gen_optimizer_rules.__file__).resolve() == generator,
          "in-process generator differs from CLI fixture")
    command = [str(generator), str(path), *args]
    stdout, stderr = io.StringIO(), io.StringIO()
    argv, previous_cwd, previous_env = sys.argv, Path.cwd(), os.environ.copy()
    try:
        sys.argv = command
        os.chdir(cwd)
        with contextlib.redirect_stdout(stdout), contextlib.redirect_stderr(stderr):
            try:
                status = gen_optimizer_rules.main()
            except SystemExit as error:
                status = error.code
    finally:
        sys.argv = argv
        os.chdir(previous_cwd)
        if os.environ != previous_env:
            os.environ.clear()
            os.environ.update(previous_env)
    return subprocess.CompletedProcess(command, status,
                                       stdout.getvalue().encode("utf-8"),
                                       stderr.getvalue().encode("utf-8"))


def check_register_packets(a, b, copy, draft, run):
    source = draft.read_text(encoding="utf-8")
    register_name = "x64_unsigned_word_divide"
    first = run(a, draft, "--inspect")
    check(first.returncode == 0 and not first.stderr, first.stderr)
    copy.write_text(source)
    second = run(b, copy, "--inspect", seed="83")
    check(second.returncode == 0 and first.stdout == second.stdout,
          "register catalog depends on path or hash seed")
    check(first.stdout == run(a, draft, "--inspect", register_name).stdout,
          "named register inspection differs from full inspection")
    quiet = run(a, draft, "--validate")
    check(quiet.returncode == 0 and not quiet.stdout and not quiet.stderr,
          "register draft validation is not quiet")
    catalog = json.loads(first.stdout)
    packet, = catalog["register_packets"]
    check(catalog["schema"] == 1 and packet["packet"] == register_name and
          packet["target"] == "x64" and packet["air_op"] == "AIR_UDIV",
          "wrong sealed x64 packet family")
    check(packet["phase"] == "native_allocation" and
          packet["scope"] == "instruction_expansion" and packet["runtime_consumer"] is False,
          "draft lost allocation boundary or advertised a consumer")
    check(packet["match"]["constructor"] == "x64_udiv64", "wrong register match")
    check(packet["match"]["operands"] == [
        {"name": name, "role": name, "type": "gpr64", "access": access}
        for name, access in (("dividend", "read"), ("divisor", "read"),
                             ("quotient", "write"), ("high", "scratch"))
    ], "invalid register operand role/class")
    expected = [
        ("fixed", [{"operand": "dividend"}, {"physical_register": "rax"}]),
        ("tied", [{"operand": "quotient"}, {"operand": "dividend"}]),
        ("early_clobber", [{"operand": "high"}, {"physical_register": "rdx"}]),
        ("excludes", [{"operand": "divisor"}, {"physical_register": "rax"},
                      {"physical_register": "rdx"}]),
    ]
    check([(r["predicate"], r["arguments"]) for r in packet["require"]] == expected,
          "register constraints or their machine operands changed")
    lines = source.splitlines()
    for req in packet["require"]:
        check(lines[req["line"] - 1].lstrip().startswith(f"require {req['predicate']}("),
              "register constraint lost source provenance")

    copy.write_text(source.replace("dividend", "n").replace("divisor", "d")
                           .replace("quotient", "q").replace("high", "scratch"))
    renamed = run(b, copy, "--inspect")
    check(renamed.returncode == 0 and not renamed.stderr, renamed.stderr)
    renamed_packet, = json.loads(renamed.stdout)["register_packets"]
    check([o["role"] for o in renamed_packet["match"]["operands"]] ==
          ["dividend", "divisor", "quotient", "high"] and
          renamed_packet["require"][1]["arguments"] == [{"operand": "q"}, {"operand": "n"}],
          "alpha-renaming changed physical roles or failed to update ties")

    mutations = (
        ("register_rules 1", "register_rules 2", b"expected register_rules 1"),
        ("packet x64_unsigned_word_divide", "rule x64_unsigned_word_divide", b"expected register packet"),
        ("phase native_allocation", "phase post_ra", b"expected phase native_allocation"),
        ("phase native_allocation", "# missing phase", b"expected"),
        ("match reg|", "match cfg|", b"expected 'match reg|'"),
        ("match reg| x64_udiv64", "match reg| x64_sdiv64", b"unknown sealed register packet family"),
        ("divisor:gpr64", "divisor:gpr32", b"must declare type gpr64"),
        ("divisor:gpr64", "dividend:gpr64", b"already-bound or reserved capture"),
        ("divisor:gpr64", "rdx:gpr64", b"reserved physical register alias"),
        (", high:gpr64)", ")", b"expected sealed x64_udiv64 with 4"),
        ("fixed(dividend, rax)", "fixed(dividend, eax)", b"expected canonical physical register alias"),
        ("fixed(dividend, rax)", "fixed(dividend, rdx)", b"fixed requires physical register alias rax"),
        ("fixed(dividend, rax)", "fixed(dividend:gpr64, rax)", b"must not redeclare a type"),
        ("fixed(dividend, rax)", "fixed(divisor, rax)", b"must use matched dividend"),
        ("tied(quotient, dividend)", "tied(dividend, quotient)", b"must use matched quotient"),
        ("tied(quotient, dividend)", "tied(quotient, missing)", b"unbound reference"),
        ("tied(quotient, dividend)", "equal_ssa(quotient, dividend)", b"expected sealed tied"),
        ("early_clobber(high, rdx)", "fixed(high, rdx)", b"expected sealed early_clobber"),
        ("excludes(divisor, rax, rdx)", "excludes(divisor, rax)", b"expected sealed excludes with 3"),
        ("excludes(divisor, rax, rdx)", "excludes(divisor, rax, rax)", b"requires physical register alias rdx"),
        ("excludes(divisor, rax, rdx)", "excludes(quotient, rax, rdx)", b"must use matched divisor"),
        ("require tied(quotient, dividend)", "# missing tie", b"expected sealed tied"),
        ("\nend\n", "\n  rewrite reg| custom_c()\nend\n", b"expected end after"),
        ("\nend\n", "\n  require arbitrary(dividend)\nend\n", b"expected end after"),
    )
    check_mutations(source, mutations, b, copy, register_name, run, "register packet")

    block = source[source.index("packet "):source.index("\nend\n") + len("\nend\n")]
    for fragment, diagnostic in (
        (block, b"duplicate register packet:"),
        (block.replace(register_name, "another_packet"), b"duplicate register packet family"),
        ("packet trailing\n", b"expected phase, register match, constraints and end"),
        ("rule stray_rule\n", b"expected register packet NAME"),
    ):
        copy.write_text(source + "\n" + fragment)
        result = run(b, copy, "--inspect", register_name)
        check(result.returncode == 1 and not result.stdout and diagnostic in result.stderr,
              "an invalid unselected packet or mixed rule leaked inspection")
    unknown = run(a, draft, "--inspect", "unlisted")
    check(unknown.returncode == 1 and not unknown.stdout and b"unknown register packet" in unknown.stderr,
          "unknown register packet did not fail cleanly")
    for args in (("out",), ("out", "--check"), ("--proofs",)):
        result = run(a, draft, *args)
        check(result.returncode == 1 and not result.stdout and b"only --validate and --inspect" in result.stderr,
              f"register draft accepted a production mode: {args}")
    return len(mutations) + 4


def check_register_cohort(a, b, copy, draft, unsigned_draft, run):
    source = draft.read_text(encoding="utf-8")
    shift = "x64_legacy_variable_shl_word"
    divide = "x64_signed_word_quotient"
    checked = run(a, draft, "--validate")
    check(checked.returncode == 0 and not checked.stdout and not checked.stderr,
          "register cohort validation is not quiet")
    copy.write_text(source)
    full = run(a, draft, "--inspect")
    check(full.returncode == 0 and not full.stderr, full.stderr)
    replay = run(b, copy, "--inspect", seed="83")
    check(replay.returncode == 0 and full.stdout == replay.stdout,
          "register cohort depends on directory/hash seed")
    doc = json.loads(full.stdout)
    shl, sdiv = doc["register_packets"]
    check(doc["schema"] == 1 and (shl["packet"], sdiv["packet"]) == (shift, divide)
          and all(p["scope"] == "instruction_expansion" and p["runtime_consumer"] is False
                  for p in (shl, sdiv)), "cohort exposed a runtime consumer or changed packet order")
    for item in (shl, sdiv):
        one = run(a, draft, "--inspect", item["packet"])
        check(one.returncode == 0 and json.loads(one.stdout)["register_packets"] == [item],
              "individual packet inspection differs from cohort")

    def formal(packet):
        return [(rule["predicate"], rule["arguments"]) for rule in packet["require"]]

    sf, df = shl["machine_form"], sdiv["machine_form"]
    check(shl["air_op"] == "AIR_SHL" and sf["encoding"] == "REX.W D3 /4 mod=3"
          and "non-immediate count" in sf["admission"] and sf["fixed_setup_writes"] == ["rcx"]
          and sf["subregister_reads"] == [{"role": "count", "physical_alias": "rcx", "slice": "cl"}]
          and sf["models_flags"] is False,
          "shift lost legacy form, full setup clobber, or narrow count read")
    check(formal(shl) == [
        ("fixed", [{"operand": "count"}, {"physical_register": "rcx"}]),
        ("tied", [{"operand": "result"}, {"operand": "data"}]),
        ("excludes", [{"operand": "data"}, {"physical_register": "rcx"}]),
    ], "shift work tie or RCX exclusion changed")
    check(sdiv["air_op"] == "AIR_SDIV" and df["encoding"] == "CQO; REX.W F7 /7 mod=3"
          and df["fixed_setup_writes"] == ["rax", "rdx"] and df["subregister_reads"] == []
          and df["models_flags"] is False,
          "signed divide lost CQO setup, quotient form, or hardware register alias effects")
    check(formal(sdiv) == [
        ("fixed", [{"operand": "dividend"}, {"physical_register": "rax"}]),
        ("tied", [{"operand": "quotient"}, {"operand": "dividend"}]),
        ("early_clobber", [{"operand": "high"}, {"physical_register": "rdx"}]),
        ("excludes", [{"operand": "divisor"}, {"physical_register": "rax"}, {"physical_register": "rdx"}]),
    ], "signed quotient lost the low tie, high setup, or divisor exclusion")
    unsigned_source = unsigned_draft.read_text(encoding="utf-8")
    unsigned = run(a, unsigned_draft, "--inspect")
    check(unsigned.returncode == 0 and not unsigned.stderr, unsigned.stderr)
    copy.write_text(unsigned_source + "\n" + source[source.index("packet " + shift):])
    combined = run(b, copy, "--inspect")
    check(combined.returncode == 0 and not combined.stderr, combined.stderr)
    packets = json.loads(combined.stdout)["register_packets"]
    check(len(packets) == 3 and packets[:1] == json.loads(unsigned.stdout)["register_packets"]
          and [p["packet"] for p in packets[1:]] == [shift, divide],
          "unsigned, legacy shift, and signed quotient cannot compose")

    mutations = (
        ("x64_shl_cl64", "x64_shl_imm64", b"unknown sealed register packet family"),
        ("x64_shl_cl64", "x64_shlx64", b"unknown sealed register packet family"),
        ("x64_shl_cl64", "x64_shr_cl64", b"unknown sealed register packet family"),
        ("count:gpr64", "count:gpr8", b"must declare type gpr64"),
        ("count:gpr64", "cl:gpr64", b"reserved physical register alias"),
        ("fixed(count, rcx)", "fixed(count, cl)", b"expected canonical physical register alias rcx"),
        ("fixed(count, rcx)", "fixed(count, rax)", b"fixed requires physical register alias rcx"),
        ("tied(result, data)", "tied(result, count)", b"must use matched data"),
        ("excludes(data, rcx)", "excludes(data, rdx)", b"excludes requires physical register alias rcx"),
        ("excludes(data, rcx)", "excludes(result, rcx)", b"must use matched data"),
        ("excludes(data, rcx)", "early_clobber(data, rcx)", b"expected sealed excludes"),
        ("x64_sdiv64_quotient", "x64_smod64", b"unknown sealed register packet family"),
        ("x64_sdiv64_quotient", "x64_sdiv32_quotient", b"unknown sealed register packet family"),
        ("tied(quotient, dividend)", "tied(quotient, high)", b"must use matched dividend"),
        ("early_clobber(high, rdx)", "fixed(high, rdx)", b"expected sealed early_clobber"),
        ("excludes(divisor, rax, rdx)", "excludes(divisor, rdx)", b"expected sealed excludes with 3"),
    )
    check_mutations(source, mutations, b, copy, divide, run, "register cohort")
    return len(mutations)


def check_memory_rules(a, b, copy, draft, run):
    source = draft.read_text(encoding="utf-8")
    name = "elide_private_frame_overwrite"
    first = run(a, draft, "--inspect")
    check(first.returncode == 0 and not first.stderr, first.stderr)
    copy.write_text(source)
    second = run(b, copy, "--inspect", seed="83")
    check(second.returncode == 0 and first.stdout == second.stdout,
          "memory catalog depends on path or hash seed")
    check(first.stdout == run(a, draft, "--inspect", name).stdout,
          "named memory inspection differs from full inspection")
    quiet = run(a, draft, "--validate")
    check(quiet.returncode == 0 and not quiet.stdout and not quiet.stderr,
          "memory draft validation is not quiet")
    catalog = json.loads(first.stdout)
    rule, = catalog["memory_rules"]
    check(catalog["schema"] == 1 and rule["category"] == "mem" and rule["rule"] == name and
          rule["runtime_consumer"] is False, "wrong read-only memory rule catalog")

    def ref(name, kind, step=None):
        return {"name": name, "type": kind, "from_proof": step}

    region, earlier, later = ref("region", "block"), ref("earlier", "air_store"), ref("later", "air_store")
    own, overwrite = rule["require"]
    check(own["proof"] == "private_frame_slot8" and own["inputs"] == [region, earlier, later] and
          own["outputs"] == [{"name": "slot", "type": "checked_frame_slot8"}],
          "frame ownership proof lost precise pair/region provenance")
    check(overwrite["proof"] == "full_unobserved_overwrite" and
          overwrite["inputs"] == [ref("slot", "checked_frame_slot8", 1), earlier, later] and
          overwrite["outputs"] == [{"name": "dead", "type": "checked_dead_store"}],
          "overwrite proof lost ownership provenance")
    check(rule["rewrite"]["constructor"] == "nop_earlier_store" and
          rule["rewrite"]["inputs"] == [earlier, ref("dead", "checked_dead_store", 2)],
          "edit gained authority over a different store or lost its proof")
    facts = rule["required_runtime_facts"]
    check(facts["private_frame_slot8"]["access_bytes"] == facts["private_frame_slot8"]["alignment_bytes"] == 8
          and "AIR_STORE" in facts["private_frame_slot8"]["stores"] and
          "AIR_VSET" not in facts["private_frame_slot8"]["stores"] and
          any("both address and RHS" in requirement for requirement in facts["nop_earlier_store"]),
          "memory contract changed eligibility or producer preservation")

    renamed = (source.replace("region:block", "body:block").replace("(region,", "(body,")
               .replace("as slot", "as range").replace("(slot,", "(range,")
               .replace("as dead", "as proof").replace("earlier, dead)", "earlier, proof)"))
    copy.write_text(renamed)
    result = run(b, copy, "--inspect")
    check(result.returncode == 0 and not result.stderr, result.stderr)
    r, = json.loads(result.stdout)["memory_rules"]
    check(r["require"][1]["inputs"][0] == ref("range", "checked_frame_slot8", 1) and
          r["rewrite"]["inputs"][1] == ref("proof", "checked_dead_store", 2),
          "alpha-renaming broke memory proof provenance")
    copy.write_text(source.replace("later) as slot", "later, slot:checked_frame_slot8)", 1)
                           .replace("later) as dead", "later, dead:checked_dead_store)", 1))
    check(run(b, copy, "--inspect").stdout == first.stdout,
          "legacy inline proof bindings changed normalized memory rule")

    ownership = "private_frame_slot8(region, earlier, later) as slot"
    unobserved = "full_unobserved_overwrite(slot, earlier, later) as dead"
    mutations = (
        ("memory_rules 1", "memory_rules 2", b"expected memory_rules 1"),
        ("match mem|", "match cfg|", b"expected 'match mem|'"),
        ("rewrite mem|", "rewrite expr|", b"rewrite category must be mem"),
        ("same_block_stores", "same_block_vsets", b"expected sealed same_block_stores"),
        ("same_block_stores", "same_block_volatile_stores", b"expected sealed same_block_stores"),
        ("same_block_stores", "same_block_atomic_stores", b"expected sealed same_block_stores"),
        ("same_block_stores", "cross_block_stores", b"expected sealed same_block_stores"),
        ("earlier:air_store", "earlier:value", b"must declare type air_store"),
        ("later:air_store", "later:air_vset", b"must declare type air_store"),
        ("later:air_store", "earlier:air_store", b"already-bound or reserved capture"),
        (ownership, "partial_overlap(region, earlier, later) as slot", b"unknown sealed proof"),
        (ownership, "unknown_frame_escape(region, earlier, later) as slot", b"unknown sealed proof"),
        (ownership, "same_value(earlier, later)", b"unknown sealed proof"),
        (ownership, ownership.replace("region", "unknown"), b"unbound reference"),
        (ownership, ownership.replace("earlier, later", "later, earlier"), b"matched stores in order"),
        (ownership, ownership.replace("as slot", "as region"), b"already-bound or reserved capture"),
        (ownership, ownership.replace("as slot", "as result_type"), b"already-bound or reserved capture"),
        (unobserved, unobserved.replace("(slot,", "(earlier,"), b"not a checked_frame_slot8"),
        (unobserved, unobserved.replace("(slot,", "(foreign,"), b"unbound reference"),
        (unobserved, unobserved.replace("earlier, later", "later, earlier"), b"same ordered store pair"),
        (unobserved, unobserved.replace("as dead", "as slot"), b"already-bound or reserved capture"),
        (unobserved, "nonobservable_call(slot, earlier, later) as dead", b"unknown sealed proof"),
        (unobserved, unobserved.replace("as dead", "as (dead, extra)"), b"requires 1 output name"),
        (f"{ownership}\n  require {unobserved}", unobserved, b"expected private_frame_slot8 then"),
        (f"{ownership}\n  require {unobserved}", f"{unobserved}\n  require {ownership}",
         b"expected private_frame_slot8 then"),
        ("nop_earlier_store(earlier, dead)", "nop_earlier_store(later, dead)", b"matched earlier store"),
        ("nop_earlier_store(earlier, dead)", "nop_earlier_store(earlier, slot)", b"not a checked_dead_store"),
        ("nop_earlier_store(earlier, dead)", "nop_earlier_store(earlier, stale)", b"unbound reference"),
        ("nop_earlier_store(earlier, dead)", "delete_rhs(earlier, dead)", b"expected sealed nop_earlier_store"),
        ("nop_earlier_store(earlier, dead)", "nop_earlier_store(earlier, dead, later)",
         b"expected sealed nop_earlier_store with 2"),
        ("rewrite mem| nop_earlier_store(earlier, dead)",
         "rewrite mem| nop_earlier_store(earlier, dead)\n"
         "  alt\n"
         "  match mem| same_block_loads(region:block, earlier:air_store, later:air_store)\n"
         "  require private_frame_zext32_loads(region, earlier, later) as slot2\n"
         "  require same_block_reload_available(slot2, earlier, later) as reuse\n"
         "  rewrite mem| copy_later_load(later, earlier, reuse)",
         b"memory rules do not support alternatives"),
    )
    check_mutations(source, mutations, b, copy, name, run, "memory recipe")
    block = source[source.index("rule " + name):source.index("\nend\n") + len("\nend\n")]
    for fragment, diagnostic in (
        (block, b"duplicate rule:"),
        (block.replace(name, "another_rule"), b"duplicate sealed memory recipe"),
        (block.replace(name, "another_rule").replace("match mem|", "match reg|"), b"expected 'match mem|'"),
    ):
        copy.write_text(source + "\n" + fragment)
        p = run(b, copy, "--inspect", name)
        check(p.returncode == 1 and not p.stdout and diagnostic in p.stderr,
              "an invalid unselected memory rule leaked inspection")
    copy.write_text(block)
    p = run(b, copy, "--validate")
    check(p.returncode == 1 and not p.stdout and b"expected 'match expr|' or 'match cfg|'" in p.stderr,
          "memory edit admitted on the production route without the draft header")
    unknown = run(a, draft, "--inspect", "unlisted")
    check(unknown.returncode == 1 and not unknown.stdout and b"unknown memory rule" in unknown.stderr,
          "unknown memory rule did not fail cleanly")
    for args in (("out",), ("out", "--check"), ("--proofs",)):
        result = run(a, draft, *args)
        check(result.returncode == 1 and not result.stdout and b"only --validate and --inspect" in result.stderr,
              f"memory draft accepted a production mode: {args}")
    return len(mutations) + 4


def check_load_reuse(a, b, copy, draft, store_draft, run):
    source = draft.read_text(encoding="utf-8")
    name = "reuse_private_frame_load32"
    first = run(a, draft, "--inspect", name)
    check(first.returncode == 0 and not first.stderr, first.stderr)
    checked = run(a, draft, "--validate")
    check(checked.returncode == 0 and not checked.stdout and not checked.stderr,
          "load reuse draft validation is not quiet")
    copy.write_text(source)
    check(run(b, copy, "--inspect", name, seed="83").stdout == first.stdout,
          "load draft depends on path/hash seed or selection")
    data = json.loads(first.stdout)
    item, = data["memory_rules"]
    check(data["schema"] == 1 and item["rule"] == name and item["runtime_consumer"] is False,
          "wrong read-only load reuse catalog")
    check(item["match"]["constructor"] == "same_block_loads" and
          item["match"]["outputs"] == [
              {"name": "region", "type": "block"}, {"name": "earlier", "type": "air_load"},
              {"name": "later", "type": "air_load"}],
          "load recipe broadened beyond same-block AIR_LOAD records")
    own, available = item["require"]
    check(own["proof"] == "private_frame_zext32_loads" and
          own["outputs"] == [{"name": "slot", "type": "checked_frame_zext32_slot"}] and
          available["proof"] == "same_block_reload_available" and
          available["inputs"][0] == {"name": "slot", "type": "checked_frame_zext32_slot", "from_proof": 1},
          "exact-type ownership is not consumed by availability proof")
    check(item["rewrite"]["constructor"] == "copy_later_load" and item["rewrite"]["inputs"] == [
        {"name": "later", "type": "air_load", "from_proof": None},
        {"name": "earlier", "type": "air_load", "from_proof": None},
        {"name": "reuse", "type": "checked_load_reuse", "from_proof": 2}],
          "later load does not use the already executed load and exact proof")
    facts = item["required_runtime_facts"]
    slot = facts["private_frame_zext32_loads"]
    check(slot["access_bytes"] == slot["alignment_bytes"] == 4 and
          "mode exactly 4" in slot["loads"] and "AIR_U64" in slot["loads"] and
          facts["same_block_reload_available"]["max_distance_records"] == 16,
          "load contract lost a width/mode/type/window guard")

    forward = run(a, draft, "--inspect", "forward_private_frame_store")
    check(forward.returncode == 0 and not forward.stderr, forward.stderr)
    check(run(b, copy, "--inspect", "forward_private_frame_store", seed="83").stdout ==
          forward.stdout, "store forward draft depends on path/hash seed")
    fitem, = json.loads(forward.stdout)["memory_rules"]
    check(fitem["rule"] == "forward_private_frame_store" and
          fitem["match"]["constructor"] == "same_block_store_load" and
          fitem["match"]["outputs"] == [
              {"name": "region", "type": "block"}, {"name": "earlier", "type": "air_store"},
              {"name": "later", "type": "air_load"}] and
          [proof["proof"] for proof in fitem["require"]] ==
              ["private_frame_exact_store_load", "same_block_forward_available"],
          "store forward recipe broadened beyond the exact ordered pair")

    store = store_draft.read_text(encoding="utf-8")
    body = source[source.index("rule " + name):source.index("\nend\n", source.index("rule " + name)) + len("\nend\n")]
    copy.write_text(store + "\n" + body)
    combined = run(b, copy, "--inspect")
    check(combined.returncode == 0 and not combined.stderr, combined.stderr)
    check([r["rule"] for r in json.loads(combined.stdout)["memory_rules"]] ==
          ["elide_private_frame_overwrite", name], "load and store contracts cannot coexist")
    copy.write_text(store + "\n" + body.replace("copy_later_load(later, earlier, reuse)",
                                                   "copy_later_load(later, earlier, dead)"))
    result = run(b, copy, "--inspect", "elide_private_frame_overwrite")
    check(result.returncode == 1 and not result.stdout and b"unbound reference: dead" in result.stderr,
          "load reused the store certificate or leaked inspection of an invalid sibling")

    mutations = (
        ("same_block_loads", "same_block_vgets", b"expected sealed same_block_stores or same_block_loads"),
        ("earlier:air_load", "earlier:air_store", b"must declare type air_load"),
        ("private_frame_zext32_loads", "private_frame_sext32_loads", b"unknown sealed proof"),
        ("private_frame_zext32_loads", "private_frame_slot8", b"expected private_frame_zext32_loads then"),
        ("private_frame_zext32_loads(region, earlier, later)", "private_frame_zext32_loads(region, later, earlier)",
         b"matched loads in order"),
        ("same_block_reload_available(slot, earlier, later)",
         "same_block_reload_available(slot, later, earlier)", b"same ordered load pair"),
        ("same_block_reload_available(slot,", "same_block_reload_available(later,", b"not a checked_frame_zext32_slot"),
        ("same_block_reload_available(slot,", "same_block_reload_available(foreign,", b"unbound reference: foreign"),
        ("same_block_reload_available", "full_unobserved_overwrite", b"expected private_frame_zext32_loads then"),
        ("copy_later_load(later, earlier, reuse)", "copy_later_load(earlier, later, reuse)",
         b"copy the matched earlier load"),
        ("copy_later_load(later, earlier, reuse)", "copy_later_load(later, earlier, slot)", b"not a checked_load_reuse"),
        ("copy_later_load(later, earlier, reuse)", "nop_earlier_store(later, reuse)", b"expected sealed copy_later_load"),
    )
    check_mutations(source, mutations, b, copy, name, run, "load recipe")
    return len(mutations) + 1


def main():
    generator, rules = (Path(arg).resolve() for arg in sys.argv[1:])
    source = rules.read_text(encoding="utf-8")
    xor = "adjust_xor_literal_equality"

    def run(cwd, path, *args, seed="1", cli=True):
        if not cli and seed == "1":
            return run_in_process(generator, cwd, path, args)
        return subprocess.run([sys.executable, "-OO", generator, path, *args],
                              cwd=cwd, env={**os.environ, "PYTHONHASHSEED": seed},
                              capture_output=True, timeout=15)

    def decode(result):
        check(result.returncode == 0 and not result.stderr, result.stderr)
        value = json.loads(result.stdout)
        check(value["schema"] == 1, "unexpected inspector schema")
        return value["rules"]

    def refs(*args):
        return [{"name": name, "type": kind, "from_proof": step} for name, kind, step in args]

    with tempfile.TemporaryDirectory() as work:
        d = Path(work)
        a, b = d / "a", d / "b"
        a.mkdir()
        b.mkdir()
        copy = b / "all.airrule"
        copy.write_text(source)
        first = run(a, rules, "--inspect")
        second = run(b, copy, "--inspect", seed="83")
        check(first.stdout == second.stdout, "inspection depends on paths or hash seed")
        catalog = decode(first)
        decode(second)
        expected = [line.split()[1] for line in source.splitlines() if line.startswith("rule ")]
        check([r["rule"] for r in catalog] == expected, "catalog has wrong source order or coverage")
        by_name = {r["rule"]: r for r in catalog}

        validated = run(a, rules, "--validate")
        check(validated.returncode == 0 and not validated.stdout and not validated.stderr,
              "successful validation is not quiet")
        proofs = run(a, rules, "--proofs")
        check(proofs.returncode == 0 and not proofs.stderr, proofs.stderr)
        check(proofs.stdout == run(b, copy, "--proofs", seed="83").stdout,
              "proof signatures depend on paths or hash seed")
        proof_schema = json.loads(proofs.stdout)
        check(proof_schema["schema"] == 1, "unexpected proof signature schema")
        signatures = {entry["proof"]: entry for entry in proof_schema["proofs"]}
        check(list(signatures) == sorted(signatures), "proof signature list is not canonical")
        check(signatures["selected_power_shifts"] == {
            "proof": "selected_power_shifts", "category": "expr",
            "inputs": ["int_type", "immediate", "immediate"],
            "outputs": ["shift_amount", "shift_amount"],
        }, "proof signatures lost typed multi-output order")
        check(signatures["same_value"]["outputs"] == [], "boolean proof invented a binding")
        tuple_source = source.replace(
            "selected_power_shifts(width, yes, no, yes_count:shift_amount, no_count:shift_amount)",
            "selected_power_shifts(width, yes, no) as (yes_count, no_count)", 1)
        check(tuple_source != source, "multi-output proof fixture is stale")
        copy.write_text(tuple_source)
        check(run(b, copy, "--inspect").stdout == first.stdout,
              "tuple proof spelling changed normalized catalog")
        copy.write_text(source)

        r, = decode(run(a, rules, "--inspect", xor))
        check(r == by_name[xor], "one-rule inspection differs from the full catalog")
        one, two = r["require"]
        check(r["category"] == "expr" and r["match"]["constructor"] == "xor_literal_compare",
              "wrong typed match")
        check((one["step"], one["proof"], one["outputs"]) ==
              (1, "xor_compare_eligible", [{"name": "domain", "type": "xor_domain"}]),
              "missing first proof result")
        check(one["inputs"] == refs(("width", "int_type", None), ("comparison", "predicate", None)),
              "wrong first proof input provenance")
        check((two["step"], two["proof"], two["outputs"]) ==
              (2, "compact_xor_compare", [{"name": "adjusted", "type": "xor_adjusted_literal"}]),
              "missing second proof result")
        check(two["inputs"] == refs(("domain", "xor_domain", 1), ("key", "immediate", None),
                                    ("literal", "immediate", None)), "proof chain is not explicit")
        check(r["rewrite"]["inputs"][-1:] == refs(("adjusted", "xor_adjusted_literal", 2)),
              "rewrite does not report its proof dependency")
        lines = source.splitlines()
        for row, prefix in ((r, f"rule {xor}"), (r["match"], "match expr| xor_literal_compare("),
                            (one, "require xor_compare_eligible("),
                            (two, "require compact_xor_compare("),
                            (r["rewrite"], "rewrite expr| compare_immediate(")):
            check(lines[row["line"] - 1].lstrip().startswith(prefix), f"wrong source location: {row}")

        r = by_name["divide_by_selected_powers"]
        proof, = r["require"]
        check(proof["outputs"] == [{"name": n, "type": "shift_amount"} for n in ("yes_count", "no_count")],
              "wrong normalized two-output proof order")
        check(r["rewrite"]["inputs"][-2:] ==
              refs(("yes_count", "shift_amount", 1), ("no_count", "shift_amount", 1)),
              "wrong multi-output proof uses")
        r = by_name["cancel_self_xor"]
        check(r["require"][0]["outputs"] == [], "boolean proof invented a binding")
        r = by_name["repeated_test_join"]
        check(r["category"] == "cfg" and r["rewrite"]["inputs"][-1:] ==
              refs(("proof", "checked_test", 1)), "CFG uses wrong proof origin")

        old = "xor_compare_eligible(width, comparison) as domain"
        new = "xor_compare_eligible(width, comparison, domain:xor_domain)"
        check(old in source, "ordered proof test is stale")
        copy.write_text(source.replace(old, new, 1))
        check(run(b, copy, "--inspect").stdout == first.stdout, "legacy proof spelling changed normalized catalog")
        copy.write_text(source.replace(old, old.replace("as domain", "as eligible"), 1)
                        .replace("compact_xor_compare(domain,", "compact_xor_compare(eligible,", 1))
        renamed, = decode(run(b, copy, "--inspect", xor))
        check(renamed["require"][1]["inputs"][0] ==
              {"name": "eligible", "type": "xor_domain", "from_proof": 1},
              "renamed capture lost its provenance")
        for old, new, error in (
            ("match expr| xor_literal_compare", "match c| xor_literal_compare", b"expected 'match expr|'"),
            ("compact_xor_compare(domain, key", "compact_xor_compare(adjusted, key", b"unbound reference: adjusted"),
            ("compact_xor_compare(domain, key", "compact_xor_compare(width, key", b"not a xor_domain"),
            ("compare_immediate(width, comparison, operand, adjusted)",
             "compare_immediate(width, comparison, operand, literal)", b"not a xor_adjusted_literal"),
            ("compare_immediate(width, comparison, operand, adjusted)",
             "custom_c(width, comparison, operand, adjusted)", b"expected sealed compare_immediate"),
        ):
            check(old in source, "invalid proof test is stale")
            copy.write_text(source.replace(old, new, 1))
            p = run(b, copy, "--inspect", "cancel_self_xor")
            check(p.returncode == 1 and not p.stdout and error in p.stderr,
                  f"invalid unselected rule leaked a catalog: {p.stderr!r}")
        for flag in ("--validate", "--proofs"):
            p = run(b, copy, flag)
            check(p.returncode == 1 and not p.stdout and b"expected sealed compare_immediate" in p.stderr,
                  f"{flag} accepted a corrupt source: {p.stderr!r}")
        copy.write_text("#" + "é" * 33000 + "\n" + source)
        p = run(b, copy, "--validate")
        limit = f"exceeds {MAX_RULE_SOURCE // 1024} KiB".encode()
        check(p.returncode == 1 and not p.stdout and limit in p.stderr,
              "multibyte comments bypassed the source byte limit")
        p = run(a, rules, "--inspect", "unknown_rule")
        check(p.returncode == 1 and not p.stdout and b"unknown rule: unknown_rule" in p.stderr,
              "unknown rule did not fail cleanly")
        for args, error in (
            (("generated", "--inspect"), b"omit output_dir"),
            (("--check", "--inspect"), b"not allowed"),
            (("--validate", "--proofs"), b"not allowed"),
            (("--validate", "--coverage"), b"not allowed"),
            (("--coverage", "--explain", xor), b"not allowed"),
            (("generated", "--coverage"), b"omit output_dir with --coverage"),
            (("generated", "--explain", xor), b"omit output_dir with --explain"),
            (("generated", "--validate"), b"omit output_dir with --validate"),
            (("generated", "--proofs"), b"omit output_dir with --proofs"),
            ((), b"output_dir is required"),
        ):
            p = run(a, rules, *args)
            check(p.returncode == 2 and not p.stdout and error in p.stderr,
                  f"invalid option combination did not fail cleanly: {p.stderr!r}")
        unsigned_draft = rules.parent / "drafts/x64-registers.airrule"
        register_negatives = check_register_packets(a, b, copy, unsigned_draft, run)
        register_negatives += check_register_cohort(
            a, b, copy, rules.parent / "drafts/x64-register-cohort.airrule", unsigned_draft, run)
        store_draft = rules.parent / "drafts/private-frame-overwrite.airrule"
        store_negatives = check_memory_rules(a, b, copy, store_draft, run)
        load_negatives = check_load_reuse(
            a, b, copy, rules.parent / "drafts/private-frame-load-reuse.airrule", store_draft, run)
        check(not list(a.iterdir()) and list(b.iterdir()) == [copy], "inspection wrote files")
    print(f"inspected {len(catalog)} production rules, three register packets and two memory drafts; "
          f"read-only determinism and {register_negatives} register / "
          f"{store_negatives} store / {load_negatives} load draft rejection cases passed")


if __name__ == "__main__":
    main()
