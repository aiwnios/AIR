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
# Source closure: files that actually include the scalar C fragment and select its arm.
# This is a QA index check, not a generator. Read only the small set of indexed scalar consumers.
expr_consumers={site for r in rules if r['family']=='expr' for site in r['consumers'].split(';')}
expr_defs={site:set(re.findall(r'^[ \t]*#[ \t]*define[ \t]+(AIR_[A-Z0-9_]+)\b',(root/site).read_text(),re.M)) for site in expr_consumers}
used=set()
for v in rules:
    p=v['C_file'];need(p);source=(root/p).read_text()
    if not v['C_sites'] or any(s not in source for s in v['C_sites'].split(';')):raise SystemExit(f'stale C symbol: {v["name"]}')
    if v['family']=='expr':
        tags=[x for x in v['C_sites'].split(';') if re.fullmatch(r'AIR_[A-Z0-9_]+',x)]
        if len(tags)!=1:raise SystemExit(f'expected one scalar C selector: {v["name"]}')
        direct={site for site,defs in expr_defs.items() if tags[0] in defs}
        if direct!=set(v['consumers'].split(';')):raise SystemExit(f'stale selector/consumer link: {v["name"]}')
    if v['family']!='expr':
        symbols=[x for x in v['C_sites'].split(';') if x]
        for site in v['consumers'].split(';'):
            t=(root/site).read_text()
            if v['consumer_kind']=='in-tree C reference outside rule body':
                if not any(re.search(r'\b'+re.escape(x)+r'\b',t) for x in symbols):raise SystemExit(f'stale C consumer: {v["name"]} {site}')
            elif v['consumer_kind']=='C inclusion, no separate in-tree rule invocation found':
                if Path(v['C_file']).name not in t:raise SystemExit(f'stale explicit adapter host: {v["name"]} {site}')
            else:raise SystemExit(f'unknown consumer kind: {v["consumer_kind"]}')
    for col in ('consumers','family_test_entries'):
        for loc in v[col].split(';'):need(loc)
    for proof in filter(None,v['checked_proofs_in_order'].split(';')):
        if proof not in proofs:raise SystemExit(f'unindexed proof {proof}')
        used.add(proof)
for v in draft:
    if v['C_owner_or_none']!='-':need(v['C_owner_or_none'])
    if v['semantic_tests']!='-':need(v['semantic_tests'])
if used!=proofs:raise SystemExit(f'proof index drift: {sorted(proofs-used)}')
print(f'{len(names)} rule IDs agree with C; {len(proofs)} proof signatures; {len(draft)} supplementary packet/recipe records; C symbols, consumers and test entry points present')
