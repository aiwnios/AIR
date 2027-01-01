#!/usr/bin/env python3
"""Check the searchable C optimizer index. This file must never participate in a product build."""
import csv, re, sys
from pathlib import Path
index=Path(sys.argv[1]) if len(sys.argv)>1 else Path(__file__).resolve().parents[1]/'docs/optimizer-rules.tsv'
root=index.parent.parent
def rows(p):
    with p.open(encoding='utf-8',newline='') as f:return list(csv.DictReader(f,delimiter='\t'))
def unique(rr):
    names=[v['name'] for v in rr]
    if len(set(names))!=len(names) or not names:raise SystemExit('duplicate or empty inventory')
    return set(names)
def need(p):
    if not (root/p).is_file():raise SystemExit(f'missing C owner, consumer or test: {p}')
rules=rows(index);names=unique(rules);proofs=unique(rows(index.with_name('optimizer-proofs.tsv')));draft=rows(index.with_name('optimizer-drafts.tsv'));unique(draft)
stats=(root/'include/air/rules/rewrite_stats.h').read_text()
ids=set(re.findall(r'^\s*AIR_RULE_STAT_(\w+),',stats,re.M))
if ids!=names:raise SystemExit(f'counter/index disagree: {sorted(ids^names)}')
used=set()
for v in rules:
    p=v['C_file'];need(p);source=(root/p).read_text()
    if not v['C_sites'] or any(s not in source for s in v['C_sites'].split(';')):raise SystemExit(f'stale C symbol: {v["name"]}')
    for col in ('consumers','family_test_entries'):
        for loc in v[col].split(';'):need(loc)
    for proof in filter(None,v['checked_proofs_in_order'].split(';')):
        if proof not in proofs:raise SystemExit(f'unindexed proof {proof}')
        used.add(proof)
for v in draft:
    if v['C_owner_or_none']!='-':need(v['C_owner_or_none']);need(v['semantic_tests'])
if used!=proofs:raise SystemExit(f'proof index drift: {sorted(proofs-used)}')
print(f'{len(names)} rule IDs agree with C; {len(proofs)} proof signatures; {len(draft)} supplementary packet/recipe records; C symbols, consumers and test entry points present')
