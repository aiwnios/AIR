#!/usr/bin/env python3
"""Recursive register-class C aggregates: exact admitted SysV source layouts."""
from pathlib import Path
import argparse, shutil, subprocess as sp, tempfile, re
p=argparse.ArgumentParser();p.add_argument('aircc');p.add_argument('--baseline');a=p.parse_args();cc=str(Path(a.aircc).resolve())
clang,gcc,opt=(shutil.which(x) for x in ('clang','gcc','opt'))
if not all((clang,gcc,opt)):
 print('SKIP: GCC and LLVM tools required');raise SystemExit(77)
def run(*cmd):
 q=sp.run(cmd,capture_output=True,timeout=120)
 assert q.returncode==0,(cmd,q.stderr.decode(errors='replace'));return q.stdout
# Every admitted signature is checked against Clang source IR independently.
# Runtime uses meaningful named fields, never compares unspecified struct padding.
cases=[
 ('Bytes','struct {unsigned char x[3];}','((Bytes){{1,42,255}})','y.x[0]==1&&y.x[1]==42&&y.x[2]==255'),
 ('Shorts','struct {short x[3];}','((Shorts){{-2,45,32767}})','y.x[0]==-2&&y.x[1]==45&&y.x[2]==32767'),
 ('Ints','struct {int x[3];}','((Ints){{1,-32,177}})','y.x[0]==1&&y.x[1]==-32&&y.x[2]==177'),
 ('Longs','struct {long x[2];}','((Longs){{1,-42}})','y.x[0]==1&&y.x[1]==-42'),
 ('Floats1','struct {float x[1];}','((Floats1){{1.25f}})','y.x[0]==1.25f'),
 ('Floats2','struct {float x[2];}','((Floats2){{1.25f,-2.5f}})','y.x[0]==1.25f&&y.x[1]==-2.5f'),
 ('Floats3','struct {float x[3];}','((Floats3){{-1.25f,2.5f,4.0f}})','y.x[0]==-1.25f&&y.x[1]==2.5f&&y.x[2]==4.0f'),
 ('Floats4','struct {float x[4];}','((Floats4){{1,2,3,4}})','y.x[0]==1&&y.x[1]==2&&y.x[2]==3&&y.x[3]==4'),
 ('Doubles','struct {double x[2];}','((Doubles){{1.5,-2.25}})','y.x[0]==1.5&&y.x[1]==-2.25'),
 ('Ptrs','struct {const char*x[2];}','((Ptrs){{"A","B"}})','*y.x[0]==\'A\'&&*y.x[1]==\'B\''),
 ('NCharLong','struct {struct {char x;long y;} a;}','((NCharLong){{5,42}})','y.a.x==5&&y.a.y==42'),
 ('NCharShort','struct {char x;struct {char y;short z;} b;}','((NCharShort){3,{4,5}})','y.x==3&&y.b.y==4&&y.b.z==5'),
 ('NIntFloat','struct {struct {int x;float y;} a; double z;}','((NIntFloat){{9,1.5f},3.5})','y.a.x==9&&y.a.y==1.5f&&y.z==3.5'),
 ('NDoubleFloat','struct {struct {double x;} a; float b;}','((NDoubleFloat){{3.25},-2.5f})','y.a.x==3.25&&y.b==-2.5f'),
 ('NPtrTail','struct {struct {const char*x;} a;short b;}','((NPtrTail){{"Z"},17})','*y.a.x==\'Z\'&&y.b==17'),
 ('NAligned','struct {struct {char x;} __attribute__((aligned(8))) a;}','((NAligned){{7}})','y.a.x==7'),
 ('UIntDouble','union {long a;double b;}','((UIntDouble){.a=-45})','y.a==-45'),
 ('UDoubleInt','union {double a;long b;}','((UDoubleInt){.a=3.25})','y.a==3.25'),
 ('UFloatInt','union {float a;int b;}','((UFloatInt){.a=-8.5f})','y.a==-8.5f'),
 ('UIntFloat','union {int a;float b;}','((UIntFloat){.a=-99})','y.a==-99'),
 ('UCharShort','union {char a;short b;}','((UCharShort){.b=-45})','y.b==-45'),
 ('UArrayShort','union {char a[3];short b;}','((UArrayShort){.a={1,2,3}})','y.a[0]==1&&y.a[1]==2&&y.a[2]==3'),
 ('U2Int','union {struct {long a;int b;} x;struct {long a;int b;} y;}','((U2Int){.y={13,-17}})','y.y.a==13&&y.y.b==-17'),
 ('UMixed','union {struct {double a;int b;} x;struct {double a;int b;} y;}','((UMixed){.x={2.25,45}})','y.x.a==2.25&&y.x.b==45'),
 ('UFP2','union {struct {double a;float b;} x;struct {double a;float b;} y;}','((UFP2){.y={2.25,4.5f}})','y.y.a==2.25&&y.y.b==4.5f'),
 ('UFloatDouble','union {float a[2];double d;}','((UFloatDouble){.a={1.75f,-3.5f}})','y.a[0]==1.75f&&y.a[1]==-3.5f'),
 ('UDoubleFloat','union {double d;float a[2];}','((UDoubleFloat){.d=-42.125})','y.d==-42.125'),
 ('USingleFloat','union {float a;float b[2];}','((USingleFloat){.b={5.5f,-7.0f}})','y.b[0]==5.5f&&y.b[1]==-7.0f'),
 ('UPointer','union {const char *p;const char *q;}','((UPointer){.p="D"})','*y.p==\'D\''),
 ('U2DifferentInt','union {struct{char x;long y;} a;struct{short x;long y;} b;}','((U2DifferentInt){.b={321,52}})','y.b.x==321&&y.b.y==52'),
 ('U2DifferentClass','union {struct{long a;float b;} x;struct{double a;long b;} y;}','((U2DifferentClass){.y={2.25,-3}})','y.y.a==2.25&&y.y.b==-3'),
 ('NUnionInt','struct {union {int i;float f;} x;int y;}','((NUnionInt){{.f=6.5f},18})','y.x.f==6.5f&&y.y==18'),
 ('NUnionSSE','struct {union{float f;float g;} x;float y;}','((NUnionSSE){{.g=-3.5f},4.75f})','y.x.g==-3.5f&&y.y==4.75f'),
 ('NUnionPtr','struct {union{const char*p;const char*q;} x;short y;}','((NUnionPtr){{.q="J"},67})','*y.x.q==\'J\'&&y.y==67'),
 ('NUnionMix','struct {char a;union{int i;float f;} u;}','((NUnionMix){7,{.i=42}})','y.a==7&&y.u.i==42'),
 ('UMissingInt', 'union {long a;long b[2];}', '((UMissingInt){.b={62,-61}})', 'y.b[0]==62&&y.b[1]==-61'),
 ('UMissingSSE', 'union {double a;double b[2];}', '((UMissingSSE){.b={3.25,-2.5}})', 'y.b[0]==3.25&&y.b[1]==-2.5'),
 ('UMissingPtr', 'union {const char*p;const char*a[2];}', '((UMissingPtr){.a={"X","Y"}})', "*y.a[0]=='X'&&*y.a[1]=='Y'"),
 ('UMissingIntTail', 'union {char a;struct {long b;short c;} x;}', '((UMissingIntTail){.x={51,52}})', 'y.x.b==51&&y.x.c==52'),
 ('UMissingFloat3', 'union {float a;float b[3];}', '((UMissingFloat3){.b={1.5f,-2.25f,3.75f}})', 'y.b[0]==1.5f&&y.b[1]==-2.25f&&y.b[2]==3.75f'),
 ('UMissingMix', 'union {float f;struct {long a;float b;} x;}', '((UMissingMix){.x={45,6.25f}})', 'y.x.a==45&&y.x.b==6.25f'),
 ('UOpaqueTail', 'struct {float x;union {char a[2];unsigned char b;} y[3];}', '((UOpaqueTail){1.5f,{{.a={1,2}},{.a={3,4}},{.a={5,6}}}})', 'y.x==1.5f&&y.y[0].a[0]==1&&y.y[0].a[1]==2&&y.y[1].a[0]==3&&y.y[1].a[1]==4&&y.y[2].a[0]==5&&y.y[2].a[1]==6'),
 ('NVec','struct {struct {V4 v;} a;}','((NVec){{(V4){1,2,3,4}}})','y.a.v[0]==1&&y.a.v[1]==2&&y.a.v[2]==3&&y.a.v[3]==4'),
 ('NVecArray','struct {V4 a[1];}','((NVecArray){{(V4){4,3,2,1}}})','y.a[0][0]==4&&y.a[0][1]==3&&y.a[0][2]==2&&y.a[0][3]==1'),
]
# Direct and indirect calls recur in both directions. Each case tests three
# actual ABI boundaries, plus the identity result and callback address itself.
types='typedef float V4 __attribute__((vector_size(16)));\n'+''.join('typedef '+typ+' '+name+';\n' for name,typ,_,_ in cases)
producer=types
producer+=r'''
#define DEF(T) extern T host_##T(T); T air_##T(T x){return x;} T air_round_##T(T x){return host_##T(x);} T air_ind_##T(T(*p)(T),T x){return p(x);}
'''+''.join(f'DEF({name})\n' for name,_,_,_ in cases)
driver=types+r'''
#include <assert.h>
#include <stdio.h>
#define DEF(T) extern T air_##T(T); extern T air_round_##T(T); extern T air_ind_##T(T(*p)(T),T); T host_##T(T x){return x;}
#define CHECK(T,V,COND) do { T x=V; T y=air_##T(x);assert(COND);y=air_round_##T(x);assert(COND);y=air_ind_##T(host_##T,x);assert(COND); } while(0)
'''+''.join(f'DEF({name})\n' for name,_,_,_ in cases)+ '\nint main(void){\n'+''.join(f'CHECK({name},{value},{condition});\n' for name,_,value,condition in cases)+r'''
CHECK(UIntDouble,((UIntDouble){.b=-3.875}),y.b==-3.875);
CHECK(UDoubleInt,((UDoubleInt){.b=987654321}),y.b==987654321);
CHECK(UFloatInt,((UFloatInt){.b=-876}),y.b==-876);
CHECK(UIntFloat,((UIntFloat){.b=1.5f}),y.b==1.5f);
CHECK(UFloatDouble,((UFloatDouble){.d=3.5}),y.d==3.5);
CHECK(UDoubleFloat,((UDoubleFloat){.a={-1,2}}),y.a[0]==-1&&y.a[1]==2);
CHECK(U2DifferentClass,((U2DifferentClass){.x={-43,2.5f}}),y.x.a==-43&&y.x.b==2.5f);
CHECK(UMissingInt,((UMissingInt){.a=-97}),y.a==-97);
CHECK(UMissingSSE,((UMissingSSE){.a=-1.125}),y.a==-1.125);
CHECK(UMissingPtr,((UMissingPtr){.p="Z"}),*y.p=='Z');
printf("%d nested/union ABI source cases match\n",44);}
'''
neg={'ptr_reinterpret':'union U{void *p;long i;}; union U f(union U x){return x;}',
 'sse_loss':'union U{struct{float a;double b;} x;struct{double a;float b;} y;};union U f(union U x){return x;}',
 'missing_selected_lane':'union U{double a;float b[3];};union U f(union U x){return x;}',
 'nested_bitfield':'struct S{struct{unsigned a:2;} x;}; struct S f(struct S x){return x;}',
 'nested_volatile':'struct S{struct{volatile long a;} x;};struct S f(struct S x){return x;}',
 'nested_overaligned':'struct S{struct{_Alignas(32) long a;} x;};struct S f(struct S x){return x;}' }
def signatures(path):
 m={}
 for line in path.read_text().splitlines():
  if not line.startswith('define ') or '@air_' not in line or '@air_round_' in line or '@air_ind_' in line:continue
  # LLVM O0 host attributes `noundef` do not affect the coercion type.
  line=line.split(')',1)[0].replace('define dso_local ','').replace('define ','').replace(' noundef','')
  line=re.sub(r' %\w+','',line);m[line.split('@air_')[1].split('(')[0]]=line
 return m
with tempfile.TemporaryDirectory() as td:
 d=Path(td);src=d/'src.c';src.write_text(producer);h=d/'host.c';h.write_text(driver)
 for tier in ('-O0','-O2','-O3'):
  ll=d/'out.ll';obj=d/'out.o';exe=d/'test';ref=d/'ref.ll'
  run(cc,'-std=gnu11',tier,'-S','-emit-llvm',str(src),'-o',str(ll));run(clang,'-std=gnu11','-O0','-S','-emit-llvm',str(src),'-o',str(ref))
  aa,bb=signatures(ll),signatures(ref);assert len(aa)==len(bb)==len(cases),(len(aa),len(bb));assert aa==bb,[(k,v,bb.get(k)) for k,v in aa.items() if v!=bb.get(k)]
  run(opt,'-passes=verify','-disable-output',str(ll));run(clang,tier,'-c',str(ll),'-o',str(obj))
  for compiler in (gcc,clang):
   run(compiler,tier,str(h),str(obj),'-o',str(exe));out=run(str(exe))
   run(compiler,tier,str(h),str(src),'-o',str(exe));assert run(str(exe))==out
  if a.baseline:
   old=d/'old.o';new=d/'new.o';run(a.baseline,tier,'-std=gnu11','-c',str(src),'-o',str(old));run(cc,tier,'-std=gnu11','-c',str(src),'-o',str(new));assert old.read_bytes()==new.read_bytes()
  print(tier,out.decode().strip())
  if shutil.which('ld.lld'):
   for mode in ('full','thin'):
    bc=d/(mode+'.bc');run(cc,'-std=gnu11',tier,'-c','-emit-llvm','-flto='+mode,str(src),'-o',str(bc));assert bc.read_bytes()[:4]==b'BC\xc0\xde'
    run(clang,tier,'-flto='+mode,'-fuse-ld=lld',str(h),str(bc),'-o',str(exe));assert run(str(exe))==out
    print(tier,mode,'LTO matches')
 for name,data in neg.items():
  bad=d/(name+'.c');bad.write_text(data);out=d/(name+'.ll');q=sp.run([cc,'-std=gnu11','-S','-emit-llvm',str(bad),'-o',str(out)],capture_output=True,timeout=30)
  assert q.returncode and (not out.exists() or not out.stat().st_size),(name,q.stderr)
  print(name,'rejected')
