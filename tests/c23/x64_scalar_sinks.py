"""Exercise native C void-result attestation and low-dword sink selection."""
from pathlib import Path
import platform
import re
import subprocess as sp
import sys
from tempfile import TemporaryDirectory

if (platform.system(), platform.machine()) != ("Linux", "x86_64"):
    sys.exit(77)
cc, host = str(Path(sys.argv[1]).resolve()), sys.argv[2]
void, narrow = "--air-x64-void-return", "--air-x64-narrow-store-load"
no_void, no_narrow = void.replace("--", "--no-"), narrow.replace("--", "--no-")
source = r"""
void swap(int *a,int *b){ int t=*a; *a=*b; *b=t; }
int *retn(int *x) {return x;}
int retzero(void){return 0;}
void nothing(void){}
long extend(const int *x){return *x;}
long both(const int *x,int *y){int s=*x;*y=s;return s;}
void observable(void (*cb)(int*),int *p){cb(p);}
void vol(volatile int *a,int *b){*b=*a;}
void atom(_Atomic int *a,int *b){*b=*a;}
void narrow16(const short *a,short *b){*b=*a;}
void narrow8(const signed char*a,signed char*b){*b=*a;}
void narrow8many(const signed char*a,signed char*b,signed char*c){signed char q=*a;*b=q;*c=q;}
void narrow16many(const short*a,short*b,short*c){short q=*a;*b=q;*c=q;}
void narrow32many(const int*a,int*b,int*c){int q=*a;*b=q;*c=q;}
void wider8(const signed char*a,short*b){*b=*a;}
void cmp8(int a,int b,unsigned char*c){*c=a<b;}
void cmp16(int a,int b,unsigned short*c){*c=a<b;}
int cmpboth(int a,int b,unsigned char*c){int q=a<b;*c=q;return q;}
void widen(const int *a,long *b){*b=*a;}
int asflag(const int *a,int *b){int q=*a;*b=q;return q<0;}
"""
abi_source=r"""
struct big { long a,b,c; }; struct big agg(struct big *x){return *x;}
struct mixed { double a; long b; }; struct mixed mixed(struct mixed *s){return *s;}
double fpret(double a){return a;} long double ldret(long double a){return a;}
void u(double x){} void takes_struct(struct big x){}
"""
oracle=r"""
#define _GNU_SOURCE
#include <stdint.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <unistd.h>
void swap(int*,int*),nothing(void),observable(void(*)(int*),int*),vol(volatile int*,int*),atom(_Atomic int*,int*),narrow16(const short*,short*),widen(const int*,long*);
void narrow8(const signed char*,signed char*),narrow8many(const signed char*,signed char*,signed char*),narrow16many(const short*,short*,short*),narrow32many(const int*,int*,int*),wider8(const signed char*,short*),cmp8(int,int,unsigned char*),cmp16(int,int,unsigned short*);
int cmpboth(int,int,unsigned char*);int *retn(int*),retzero(void),asflag(const int*,int*);long extend(const int*),both(const int*,int*);
static void mutate(int *p){*p^=0x5a5a;}
int main(void){
 size_t n=(size_t)sysconf(_SC_PAGESIZE);char*p=mmap(0,n*2,3,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);if(p==MAP_FAILED||mprotect(p+n,n,PROT_NONE))return 1;
 int *edge=(int*)(p+n-4);uint32_t a=0xcafef00d,b=0x85ec32ad;
 for(int i=0;i<4096;i++){a=a*1664525u+1013904223u;b=b*69069u+1u;*edge=(int)a;int x=(int)b,y=0;swap(edge,&x);if(*edge!=(int)b||x!=(int)a)return 2;swap(edge,edge);if(*edge!=(int)b)return 3;
 if(extend(edge)!=(long)(int)b||both(edge,&y)!=(long)(int)b||y!=(int)b||retzero()||retn(edge)!=edge)return 4;
 if(asflag(edge,&y)!=((int)b<0)||y!=(int)b)return 5;vol(edge,&y);if(y!=(int)b)return 6;
 _Atomic int v=(int)b;atom(&v,&y);if(y!=(int)b)return 7;long w=0;widen(edge,&w);if(w!=(long)(int)b)return 8;
 short q=(short)b,z=0,h=0;narrow16(&q,&z);if(z!=q)return 9;narrow16many(&q,&z,&h);if(z!=q||h!=q)return 11;
 signed char *last=(signed char*)(p+n-1),c=(signed char)b,u=0,v8=0;*last=c;narrow8(last,&u);narrow8many(last,&u,&v8);if(u!=c||v8!=c)return 12;wider8(last,&h);if(h!=c)return 13;
 int mi=0,mj=0;*edge=(int)b;narrow32many(edge,&mi,&mj);if(mi!=(int)b||mj!=(int)b)return 14;
 unsigned char byte=0;unsigned short word=0;int cmp=(int)a<(int)b;cmp8((int)a,(int)b,&byte);cmp16((int)a,(int)b,&word);if(byte!=cmp||word!=cmp||cmpboth((int)a,(int)b,&byte)!=cmp||byte!=cmp)return 15;
 nothing();observable(mutate,edge);if(*edge!=((int)b^0x5a5a))return 10;}
 return munmap(p,n*2)!=0;}
"""
with TemporaryDirectory() as td:
    d=Path(td); src=d/'input.c'; ref=d/'oracle.c'; obj=d/'out.o'; exe=d/'test'
    src.write_text(source); ref.write_text(oracle)
    def build(args, checks=False):
        sp.run([cc,'-fno-asynchronous-unwind-tables',*args,'-c',src,'-o',obj],check=True,capture_output=True)
        if checks:
            sp.run([host,'-O2',obj,ref,'-o',exe],check=True)
            sp.run([exe],check=True)
        return obj.read_bytes()
    def body(name):
        s=sp.check_output(['objdump','-d','-Mintel','--no-show-raw-insn','--disassemble='+name,obj],text=True)
        return tuple(v.strip() for v in re.findall(r'^\s*[0-9a-f]+:\s+([^\n]+)',s,re.M))
    controls={}; names=('swap','nothing','retzero','retn','extend','both','vol','atom','narrow16','widen','asflag','narrow8','narrow8many','narrow16many','narrow32many','wider8','cmp8','cmp16','cmpboth')
    for v,n in [(False,False),(True,False),(False,True),(True,True)]:
        build(['-O3-aggressive',void if v else no_void,narrow if n else no_narrow],True)
        controls[v,n]={k:body(k) for k in names}
    for v in [False,True]:
        for n in [False,True]:
            c=controls[v,n]; swap=c['swap']; assert sum('movsxd' in x for x in swap)==(0 if n else 2),swap
            assert any(re.match(r'xor\s+eax,eax',x) for x in c['nothing'])!=v,c['nothing']
            assert c['nothing'][-1]=='ret'
            for k in ('retzero','retn','extend','both','asflag'):
                assert c[k]==controls[False,False][k],(k,c[k])
            for k in ('vol','atom','widen','wider8','cmp16','cmpboth'):
                assert c[k]==controls[v,False][k],(k,c[k])
            for k in ('narrow8','narrow8many','narrow16','narrow16many','narrow32many'):
                assert sum(('movsx' in x) for x in c[k])==(0 if n else 1),(k,c[k])
            assert sum('movzx' in x for x in c['cmp8'])==(0 if n else 1),c['cmp8']
    for locals_flag in ('--air-direct-locals','--no-air-direct-locals'):
        build(['-O3-aggressive',locals_flag,void,narrow],True)
        assert not any('movsxd' in x for x in body('swap')),locals_flag
        build(['-O3-aggressive',locals_flag,void,no_narrow],True)
        assert sum('movsxd' in x for x in body('swap'))==2,locals_flag
    default=build(['-O3-aggressive']); assert default==build(['--air-tier3',void,narrow]);
    assert default==build(['-O3-aggressive',no_void,void,no_narrow,narrow]);
    for opts in (['-O0'],['-O2'],['-O3'],['-O3-aggressive','-O3'],['-O3-aggressive','--air-schedule=fast'],
                 ['-O3-aggressive','-g'],['-O3-aggressive','-fasynchronous-unwind-tables'],['-O3-aggressive','-mabi=ms'],['-O3-aggressive','-mabi=sysv']):
        assert build([*opts,void,narrow])==build([*opts,no_void,no_narrow]),opts
    src.write_text(abi_source)
    assert build(['-O3-aggressive',void,narrow])==build(['-O3-aggressive',no_void,no_narrow])
    src.write_text('void u(void){} extern void v(void) __attribute__((alias("u")));')
    assert build(['-O3-aggressive',void,narrow])==build(['-O3-aggressive',no_void,no_narrow])
    src.write_text('void u(void){} extern void alias(void) __attribute__((alias("u"))); void independent(void){}')
    build(['-O3-aggressive',no_void,no_narrow]); target,other=body('u'),body('independent')
    build(['-O3-aggressive',void,narrow]); assert body('u')==target and body('independent')!=other
    src.write_text('void swap(int*a,int*b){int t=*a;*a=*b;*b=t;}')
    for target in ['aarch64-linux-gnu','riscv64-linux-gnu','wasm32-wasi','wasm64-wasi']:
        opts=['-O3-aggressive','-ffreestanding','--target='+target]
        if target.startswith('wasm'):opts.append('--wasm-object')
        assert build([*opts,void,narrow])==build([*opts,no_void,no_narrow]),target

# A local length forwarded from a call should not also be written to
# its stack home. Compare stores with reloads so caller saves are allowed.
with TemporaryDirectory() as td:
    d = Path(td)
    (d / "frame.c").write_text("""
        extern unsigned long length(const char *);
        extern int consume(const char *, unsigned long, const char **, int);
        extern int inspect(const unsigned *);
        int measure(const char *p, const char **q, int n) {
            unsigned long l;
            if (!p) return 0;
            l = length(p) + 1;
            return consume(p, l, q, n);
        }
        int escaped(unsigned x) {
            unsigned a[2] = {x, x + 7};
            if (x) return inspect(a);
            return 0;
        }
        unsigned partial(unsigned x, unsigned index) {
            unsigned a[2] = {x, x + 7};
            if (!x) return 0;
            return ((unsigned char *)a)[index];
        }
        unsigned observed(unsigned x) {
            volatile unsigned a[2];
            if (!x) return 0;
            a[0] = x;
            a[0] = x + 1;
            return a[0];
        }
    """)
    (d / "host.c").write_text("""
        extern int measure(const char *, const char **, int), escaped(unsigned);
        extern unsigned partial(unsigned, unsigned), observed(unsigned);
        unsigned long length(const char *p) { return *p; }
        int consume(const char *p, unsigned long l, const char **q, int n) {
            *q = p; return n + l;
        }
        int inspect(const unsigned *p) { return p[0] + p[1]; }
        int main(void) {
            const char *p = "a", *q = 0;
            if (measure(0,&q,1) || measure(p,&q,2) != 100 || q != p) return 1;
            for (unsigned i = 1; i < 2048; ++i) {
                unsigned x = i * 0x1234567u, a[2] = {x, x + 7};
                if (escaped(i) != 2*i+7 || observed(x) != x+1) return 2;
                for (unsigned j = 0; j < sizeof a; ++j)
                    if (partial(x,j) != ((unsigned char *)a)[j]) return 3;
            }
        }
    """)
    obj = d / "frame.o"
    sp.run([cc, "-O3", "-c", d / "frame.c", "-o", obj], check=True)
    sp.run([host, "-O2", obj, d / "host.c", "-o", d / "frame"], check=True)
    sp.run([d / "frame"], check=True)
    def frame_ops(name):
        return sp.check_output(["objdump", "-d", "-Mintel", "--no-show-raw-insn",
                                "--disassemble=" + name, obj], text=True)
    code = frame_ops("measure")
    stores = re.findall(r"mov\s+QWORD PTR (\[rbp-0x[0-9a-f]+\]),", code)
    for slot in stores:
        assert ",QWORD PTR " + slot in code, code
    code = frame_ops("observed")
    assert len(re.findall(r"mov\s+DWORD PTR \[", code)) >= 2, code
print('x64 scalar sinks, write-only frames, native oracles and ABI vetoes passed')
