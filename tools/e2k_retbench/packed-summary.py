#!/usr/bin/env python3
"""Retain every matched Elbrus packed/SWAR pair, including observed tails."""
from collections import defaultdict
import csv
import statistics as st
import sys
D=defaultdict(dict)
for r in csv.DictReader(open(sys.argv[1])):
 r={k:int(v) for k,v in r.items()}
 D[tuple(r[k] for k in ('kind','lane','factor','banks','n','pair'))][r['mode']]=r
assert len(D)==3024 and all(set(x)=={0,1} for x in D.values())
print(f'{len(D)} exact pairs; 2 storage, 2 widths, 6 factors, 3 banks, 6 trip lengths, 7 pairs')
def data(what,n=None,mode=None):
 k,l,f,b=what
 return [(x,e) for x,e in D.items() if x[:4]==what and (n is None or x[4]==n)]
def arr(what,n,m,k):
 return [k(v[m]) for _,v in data(what,n)]
def med(what,n,m,k):
 return st.median(arr(what,n,m,k))
def ticks(r):return r['tick']/r['repeats']
def comp(r):return r['compile_ns']/1000
def pct(a,b):return round((b/a-1)*100,2)
def paired(what,n,func=ticks):
 return round((st.median(func(v[1])/func(v[0]) for _,v in data(what,n))-1)*100,2)
for k in [1,2]:
 for l in [1,4]:
  print('\nFORMAT',k,'LANE',l,'(kind1=unaligned snapshot via pack; kind2=aligned quad LSU)')
  base=[med((k,l,0,1),n,0,ticks) for n in (0,1,4,16,256,2048)]
  print('scalar factor0 ticks',base)
  for b in [1,2,4]:
   print('banks',b)
   for f in [0,2,4,8,16,32]:
    q=(k,l,f,b)
    trip=(0,1,4,16,256,2048)
    tm=[med(q,n,1,ticks) for n in trip]; pair=[paired(q,n) for n in trip]
    c=[med(q,None,m,comp) for m in (0,1)]
    mx=[max(arr(q,2048,m,ticks)) for m in (0,1)]
    v=next(iter(data(q,2048)))[1]
    cols=tuple(v[1][x] for x in ('bytes','packets','als','window','spills','spill_ld','spill_st','qp0','qp3'))
    print(f'{f:2}', 'PAIR%',pair,'vsSWAR0', [pct(a,b) for a,b in zip(base,tm)],
          'times=',list(map(lambda x:round(x,2),tm)),
          'compile=',list(map(lambda x:round(x,1),c)),
          'max2048=',list(map(lambda x:round(x,1),mx)),
          '(B,pk,ALS,WD,spill,ld,st,q0,q3)=',cols,
          'bestcompile%',pct(*c))
# Max regressions per shape at each length; retain all observations
candidate_smaller=max_regret=0;worst=None;count=0
for q in sorted({k[:4] for k in D}):
 for n in [0,1,4,16,256,2048]:
  left=max(arr(q,n,0,ticks));right=max(arr(q,n,1,ticks))
  if right<=left:candidate_smaller+=1
  ratio=right/left
  if ratio>max_regret:max_regret=ratio;worst=(q,n,left,right)
  count+=1
print('\nMaximum nonworse',candidate_smaller,count,'worst',worst,round((max_regret-1)*100,2))
