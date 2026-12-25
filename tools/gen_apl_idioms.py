#!/usr/bin/env python3
"""Declarative APLcart/Dyalog Idiom Rule Compiler for AIRPL.

Compiles apl/idioms.rules into a pure static C header (apl/idioms_gen.h)
containing a flat switch-dispatched matcher over AplAst with zero runtime
rule parsing, zero allocations, and zero linked lists.

Usage:
  python3 tools/gen_apl_idioms.py apl/idioms.rules apl/idioms_gen.h
  python3 tools/gen_apl_idioms.py --check apl/idioms.rules apl/idioms_gen.h
"""
import argparse
import re
import sys
from pathlib import Path

VALID_PRIMS = {
    "ADD", "SUB", "MUL", "DIV", "POW", "LOG", "MIN", "MAX", "MOD",
    "LT", "LE", "EQ", "GE", "GT", "NE", "AND", "OR", "NOT",
    "RHO", "IOTA", "COMMA", "TRANSPOSE", "REVERSE", "REVERSE1",
    "TALLY", "TAKE", "DROP", "RIGHT", "LEFT", "FIRST",
    "GRADE_UP", "GRADE_DOWN", "COMPRESS", "COMPRESS1",
}

TOKEN_RE = re.compile(r"\s*(?:(\$[A-Za-z_][A-Za-z0-9_]*)|([A-Za-z_][A-Za-z0-9_]*)|(-?[0-9]+(?:\.[0-9]+)?)|([(),]))")


class PatParser:
    def __init__(self, text: str):
        self.tokens = []
        pos = 0
        while pos < len(text):
            if text[pos].isspace():
                pos += 1
                continue
            m = TOKEN_RE.match(text, pos)
            if not m:
                raise ValueError(f"Unexpected token in pattern at: {text[pos:]!r}")
            tok = m.group(1) or m.group(2) or m.group(3) or m.group(4)
            self.tokens.append(tok)
            pos = m.end()
        self.pos = 0

    def peek(self):
        return self.tokens[self.pos] if self.pos < len(self.tokens) else None

    def take(self, expected=None):
        tok = self.peek()
        if expected is not None and tok != expected:
            raise ValueError(f"Expected {expected!r}, got {tok!r}")
        self.pos += 1
        return tok

    def parse(self):
        tok = self.take()
        if tok is None:
            raise ValueError("Empty pattern")
        if tok.startswith("$"):
            return ("var", tok[1:])
        if self.peek() == "(":
            self.take("(")
            args = []
            if self.peek() != ")":
                while True:
                    args.append(self.parse())
                    if self.peek() == ",":
                        self.take(",")
                    else:
                        break
            self.take(")")
            return ("call", tok, args)
        if tok in VALID_PRIMS:
            return ("prim", tok)
        try:
            float(tok)
            return ("num", tok)
        except ValueError:
            raise ValueError(f"Unknown pattern atom: {tok!r}")


def parse_rules(src: str):
    rules = []
    cur = None
    for lineno, raw in enumerate(src.splitlines(), 1):
        line = raw.strip()
        if not line or line.startswith("#"):
            continue
        if line.startswith("idiom "):
            if cur is not None:
                raise ValueError(f"Line {lineno}: nested idiom block")
            name = line[len("idiom "):].strip()
            if not re.match(r"^[A-Za-z_][A-Za-z0-9_]*$", name):
                raise ValueError(f"Line {lineno}: invalid idiom name {name!r}")
            cur = {"name": name, "line": lineno, "match": None, "guards": [], "action": None}
        elif line == "end":
            if cur is None:
                raise ValueError(f"Line {lineno}: stray 'end'")
            if cur["match"] is None or cur["action"] is None:
                raise ValueError(f"Line {lineno}: idiom {cur['name']!r} missing match or action")
            rules.append(cur)
            cur = None
        elif cur is None:
            raise ValueError(f"Line {lineno}: expected 'idiom <name>', got {line!r}")
        elif line.startswith("match "):
            p = PatParser(line[len("match "):].strip())
            cur["match"] = p.parse()
            if p.peek() is not None:
                raise ValueError(f"Line {lineno}: trailing pattern tokens: {p.peek()!r}")
        elif line.startswith("guard "):
            cur["guards"].append(line[len("guard "):].strip())
        elif line.startswith("action "):
            cur["action"] = line[len("action "):].strip()
        else:
            raise ValueError(f"Line {lineno}: unknown directive {line!r}")
    if cur is not None:
        raise ValueError(f"Unterminated idiom {cur['name']!r}")
    return rules


def top_kind(pat):
    if pat[0] != "call":
        raise ValueError(f"Top-level idiom match must be index/monad/dyad, got {pat!r}")
    kind_map = {"index": "APL_N_INDEX", "monad": "APL_N_MONAD", "dyad": "APL_N_DYAD"}
    if pat[1] not in kind_map:
        raise ValueError(f"Unsupported top-level constructor {pat[1]!r}")
    return kind_map[pat[1]]


def compile_pat(pat, expr_c, conds, bindings, tmp_counter):
    tag = pat[0]
    if tag == "var":
        name = pat[1]
        if name in bindings:
            conds.append(f"apl_ast_same_expr(ast, {bindings[name]}, {expr_c})")
        else:
            bindings[name] = expr_c
        return
    if tag == "prim":
        conds.append(f"({expr_c} && ast->nodes[{expr_c}].kind == APL_N_PRIM && ast->nodes[{expr_c}].prim == APL_P_{pat[1]})")
        return
    if tag == "call":
        fn, args = pat[1], pat[2]
        if fn == "lit":
            if len(args) != 1 or args[0][0] != "num":
                raise ValueError(f"lit() expects one numeric literal, got {args!r}")
            conds.append(f"apl_ast_is_scalar_lit(ast, {expr_c}, (double)({args[0][1]}))")
            return
        if fn == "reduce":
            if len(args) != 1 or args[0][0] != "prim":
                raise ValueError(f"reduce() expects a primitive name, got {args!r}")
            conds.append(
                f"({expr_c} && ast->nodes[{expr_c}].kind == APL_N_DERIVED1 && "
                f"ast->nodes[{expr_c}].mod == APL_OP_REDUCE && "
                f"ast->nodes[{expr_c}].a && ast->nodes[ast->nodes[{expr_c}].a].kind == APL_N_PRIM && "
                f"ast->nodes[ast->nodes[{expr_c}].a].prim == APL_P_{args[0][1]})"
            )
            return
        if fn == "scan":
            if len(args) != 1 or args[0][0] != "prim":
                raise ValueError(f"scan() expects a primitive name, got {args!r}")
            conds.append(
                f"({expr_c} && ast->nodes[{expr_c}].kind == APL_N_DERIVED1 && "
                f"ast->nodes[{expr_c}].mod == APL_OP_SCAN && "
                f"ast->nodes[{expr_c}].a && ast->nodes[ast->nodes[{expr_c}].a].kind == APL_N_PRIM && "
                f"ast->nodes[ast->nodes[{expr_c}].a].prim == APL_P_{args[0][1]})"
            )
            return
        if fn == "outer":
            if len(args) != 1 or args[0][0] != "prim":
                raise ValueError(f"outer() expects a primitive name, got {args!r}")
            conds.append(
                f"({expr_c} && ast->nodes[{expr_c}].kind == APL_N_DERIVED2 && "
                f"ast->nodes[{expr_c}].mod == APL_OP_OUTER && "
                f"ast->nodes[{expr_c}].b && ast->nodes[ast->nodes[{expr_c}].b].kind == APL_N_PRIM && "
                f"ast->nodes[ast->nodes[{expr_c}].b].prim == APL_P_{args[0][1]})"
            )
            return
        if fn == "index":
            if len(args) != 2:
                raise ValueError(f"index() expects 2 args, got {len(args)}")
            conds.append(f"({expr_c} && ast->nodes[{expr_c}].kind == APL_N_INDEX)")
            compile_pat(args[0], f"ast->nodes[{expr_c}].a", conds, bindings, tmp_counter)
            compile_pat(args[1], f"ast->nodes[{expr_c}].b", conds, bindings, tmp_counter)
            return
        if fn == "monad":
            if len(args) != 2:
                raise ValueError(f"monad() expects 2 args, got {len(args)}")
            conds.append(f"({expr_c} && ast->nodes[{expr_c}].kind == APL_N_MONAD)")
            compile_pat(args[0], f"ast->nodes[{expr_c}].a", conds, bindings, tmp_counter)
            compile_pat(args[1], f"ast->nodes[{expr_c}].b", conds, bindings, tmp_counter)
            return
        if fn == "dyad":
            if len(args) != 3:
                raise ValueError(f"dyad() expects 3 args, got {len(args)}")
            conds.append(f"({expr_c} && ast->nodes[{expr_c}].kind == APL_N_DYAD)")
            compile_pat(args[0], f"ast->nodes[{expr_c}].a", conds, bindings, tmp_counter)
            compile_pat(args[1], f"ast->nodes[{expr_c}].b", conds, bindings, tmp_counter)
            compile_pat(args[2], f"ast->nodes[{expr_c}].c", conds, bindings, tmp_counter)
            return
        raise ValueError(f"Unknown pattern constructor {fn!r}")
    raise ValueError(f"Unexpected pattern node {pat!r}")


def generate_header(rules):
    grouped = {"APL_N_INDEX": [], "APL_N_MONAD": [], "APL_N_DYAD": []}
    for r in rules:
        grouped[top_kind(r["match"])].append(r)

    out = []
    out.append("/* AUTO-GENERATED by tools/gen_apl_idioms.py from apl/idioms.rules.")
    out.append(" * Do not edit by hand; regenerate via:")
    out.append(" *   python3 tools/gen_apl_idioms.py apl/idioms.rules apl/idioms_gen.h")
    out.append(" */")
    out.append("#ifndef AIR_APL_IDIOMS_GEN_H")
    out.append("#define AIR_APL_IDIOMS_GEN_H")
    out.append("")
    out.append("static AplStatus apl_match_and_run_idiom(AplCtx *ctx, const AplAst *ast,")
    out.append("                                         AplExprId id, AplArray *out,")
    out.append("                                         bool *handled) {")
    out.append("  if (!id || id >= ast->len || !ctx->use_idioms) return APL_OK;")
    out.append("  switch (ast->nodes[id].kind) {")

    for kind in ("APL_N_INDEX", "APL_N_MONAD", "APL_N_DYAD"):
        if not grouped[kind]:
            continue
        out.append(f"  case {kind}: {{")
        for r in grouped[kind]:
            conds = []
            bindings = {}
            compile_pat(r["match"], "id", conds, bindings, [0])
            # Drop redundant top-level kind check since we already switched on kind.
            conds = conds[1:]
            for g in r["guards"]:
                conds.append(f"({g})")
            action = r["action"]
            for bname, bexpr in sorted(bindings.items(), key=lambda kv: -len(kv[0])):
                action = re.sub(r"\$" + re.escape(bname) + r"\b", bexpr, action)
            if "$" in action:
                raise ValueError(f"Unbound capture in action of idiom {r['name']!r}: {action}")
            out.append(f"    /* idiom {r['name']} (idioms.rules:{r['line']}) */")
            if conds:
                out.append("    if (" + " &&\n        ".join(conds) + ") {")
            else:
                out.append("    {")
            out.append(f"      AplStatus st = {action};")
            out.append("      if (*handled) return st;")
            out.append("    }")
        out.append("    break;")
        out.append("  }")

    out.append("  default:")
    out.append("    break;")
    out.append("  }")
    out.append("  return APL_OK;")
    out.append("}")
    out.append("")
    out.append("#endif /* AIR_APL_IDIOMS_GEN_H */")
    return "\n".join(out) + "\n"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--check", action="store_true", help="verify output file is up to date")
    ap.add_argument("rules", type=Path)
    ap.add_argument("output", type=Path)
    args = ap.parse_args()

    rules = parse_rules(args.rules.read_text(encoding="utf-8"))
    generated = generate_header(rules)
    if args.check:
        if not args.output.exists() or args.output.read_text(encoding="utf-8") != generated:
            sys.stderr.write(f"ERROR: {args.output} is out of date with {args.rules}\n")
            return 1
        return 0
    args.output.write_text(generated, encoding="utf-8")
    print(f"Generated {args.output} ({len(rules)} idioms)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
