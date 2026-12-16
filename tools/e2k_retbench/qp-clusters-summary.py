#!/usr/bin/env python3
"""Matched factor/bank/lane/n blocks for the native QP cluster experiment."""
import collections
import csv
import statistics
import sys

groups=collections.defaultdict(dict)
with open(sys.argv[1]) as inp:
    for row in csv.DictReader(inp):
        r={k:int(v) for k,v in row.items()}
        k=tuple(r[t] for t in ('factor','banks','lane','n','pair'))
        assert r['mode'] not in groups[k]
        groups[k][r['mode']]=r
assert len(groups)==1470 and all(set(e)=={0,1,2} for e in groups.values())

def cells(f,b,w,n):
    return [e for k,e in groups.items() if k[:3]==(f,b,w) and (n is None or k[3]==n)]
def ticks(r):
    return r['tick']/r['repeats']
def comp(r):
    return r['compile_ns']/1000
def pct(x,y):
    return 100*(y/x-1)
def med(e,m,fn):
    return statistics.median(fn(x[m]) for x in e)
def fmt(q):
    return '/'.join(f'{x:.2f}' for x in q)
print('1470 exact three-mode groups; mode 0 ordered, 1 independent, 2 cluster-pinned.')
for f in (2,4,8,16,32):
  for bank in (1,2,4):
    print(f'\nfactor={f} banks={bank} byte lanes')
    for n in (0,1,4,16,40,256,2048):
        e=cells(f,bank,1,n)
        t=[med(e,m,ticks) for m in range(3)]
        matched=[statistics.median(pct(ticks(x[0]),ticks(x[m])) for x in e) for m in (1,2)]
        mx=[max(ticks(x[m]) for x in e) for m in range(3)]
        print(f'{n:4} med={fmt(t)} paired_pct={fmt(matched)} max={fmt(mx)}')
    e=cells(f,bank,1,None)
    print('compile_us='+fmt([med(e,m,comp) for m in range(3)]))
    for m in range(3):
        q=e[0][m]
        print('mode',m,'B,packet,cycle,ALS,WD,QP0,QP3,pairedQP,maxLd,maxSt',
              [q[k] for k in ('bytes','body_packets','body_cycles','body_als','wd','qp0','qp3','dual','peak_ld','peak_st')])
for m in (1,2):
  nwin=0;worst=(0,None)
  for key in sorted({k[:4] for k in groups}):
    e=cells(*key)
    base=max(ticks(x[0]) for x in e)
    trial=max(ticks(x[m]) for x in e)
    nwin+=trial<=base
    if pct(base,trial)>worst[0]:
      worst=(pct(base,trial),(key,base,trial))
  print(f'mode={m} observed maxima nonworse={nwin}/210 worst={worst}')
for w in (1,4):
  for m in range(3):
    score,key=min((med(cells(f,b,w,2048),m,ticks),(f,b)) for f in (2,4,8,16,32) for b in (1,2,4))
    print('LONG winner lane',w,'mode',m,'factor,banks',key,'med',score)
