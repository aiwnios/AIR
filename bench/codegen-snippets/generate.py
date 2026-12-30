"""Deterministic, defined unsigned C function corpus; no external packages."""
from pathlib import Path
import hashlib
import json
import random
import re

PATTERNS = (
    "expression_tree", "shared_dag", "affine", "scale_add", "mul_high",
    "constant_div", "rotate_const", "rotate_variable", "extract_bits",
    "insert_bits", "swap_bytes", "narrow_unsigned", "clamp", "choose",
    "boolean_mask", "bitfield_value", "small_record", "record_select",
    "indexed_load", "indexed_store", "byte_copy", "fixed_reduce", "bounded_reduce",
    "pure_helper", "bitfield_pointer",
)

def make(pattern, name, seed, signature):
    r=random.Random(seed)
    bits=r.choice((32,64)); typ=f"uint{bits}_t"; full=(1<<bits)-1
    def lit(v): return f"((U)UINT{bits}_C({v&full}))"
    def randval(): return r.choice((r.randrange(1,256),r.getrandbits(bits),1<<r.randrange(bits),full>>r.randrange(bits)))
    a,b,c=r.sample(["x","y","z"],3)
    s=r.randrange(1,bits); v=r.randrange(1,min(17,bits)); off=r.randrange(bits-v+1)
    op=r.choice(["+","^","-","|"]); op2=r.choice(["^","+","-"]); k=lit(randval())
    def expr(depth):
        if depth<=0 or r.randrange(7)==0:return r.choice([a,b,c,lit(randval())])
        g=r.randrange(5)
        if g==0:return f"(~{expr(depth-1)})"
        if g==1:return f"({expr(depth-1)} {r.choice(['<<','>>'])} {r.randrange(1,bits)}u)"
        return f"({expr(depth-1)} {r.choice(['+','-','*','^','&','|'])} {expr(depth-1)})"
    pre=""; body=""
    if pattern=="expression_tree":
        body=f"return {expr(r.randrange(2,5))};"
    elif pattern=="shared_dag":
        body=f"U t={a} {op} ({b} >> {s}); U q=t {op2} {k}; return (q*{c}) {op2} ((t<<{v}) ^ q);"
    elif pattern=="affine":
        body=f"return ({a} {op2} {k})*{lit(r.choice([3,5,7,9,13,17,31,33,65]))} {op2} {b};"
    elif pattern=="scale_add":
        scale=r.choice([3,5,7,9,15,17,31,33,63,65,127]);body=f"return {a}*{lit(scale)} {op2} ({b} << {r.randrange(4)});"
    elif pattern=="mul_high":
        body=f"uint64_t m=(uint64_t)(uint32_t){a}*(uint32_t)({b} {op2} {k}); return ((uint32_t)(m>>32)) {op2} (uint32_t){c};"
    elif pattern=="constant_div":
        d=lit(r.choice([3,5,6,7,9,10,11,13,15,19,23,31,37,63,97,255]));body=f"U t={a} {op2} {b}; return (t {r.choice(['/','%'])} {d}) {op2} {c};"
    elif pattern=="rotate_const":
        body=f"U t={a} {op2} {b}; return ((t<<{s})|(t>>{bits-s})) {op2} {c};"
    elif pattern=="rotate_variable":
        body=f"unsigned n=(unsigned){b}&{bits-1}u; U t={a} {op2} {k}; return ((t<<n)|(t>>((0u-n)&{bits-1}u))) {op2} {c};"
    elif pattern=="extract_bits":
        body=f"return (({a}>>{off})&{lit((1<<v)-1)}) {op2} {b};"
    elif pattern=="insert_bits":
        mask=((1<<v)-1)<<off;body=f"U m={lit(mask)}; return (({a}&~m)|(({b}<<{off})&m)) {op2} {c};"
    elif pattern=="swap_bytes":
        i,j=r.sample(range(bits//8),2);body=f"U m=(({a}>>{i*8})^({a}>>{j*8}))&255u; return {a}^(m<<{i*8})^(m<<{j*8});"
    elif pattern=="narrow_unsigned":
        narrow=r.choice(['uint8_t','uint16_t','uint32_t']);body=f"U u=({narrow})({a} {op2} {b}); return (u<<{s}) {op2} ({narrow}){c};"
    elif pattern=="clamp":
        lo=r.randrange(1,256);hi=r.randrange(512,65536);body=f"U t={a} {op2} {b}; return t<{lit(lo)}?{lit(lo)}:t>{lit(hi)}?{lit(hi)}:t;"
    elif pattern=="choose":
        body=f"U u={a} {op2} {k}; return u {r.choice(['<','>','!=','=='])} {b}?({c} {op2} u):({b} {op2} {c});"
    elif pattern=="boolean_mask":
        body=f"U t=(U)0-(U)({a} {r.choice(['<','>','!=','=='])} {b}); return ({c}&t)|({k}&~t);"
    elif pattern=="bitfield_value":
        p,q=r.randrange(2,12),r.randrange(3,11)
        body=f"struct B{{unsigned a:{p}; unsigned b:{q}; unsigned c:8;}} t={{(unsigned){a},(unsigned){b},(unsigned){c}}}; t.b=(unsigned)t.b {op2} (unsigned)t.c; return (U)t.a {op2} ((U)t.b<<{s});"
    elif pattern=="bitfield_pointer":
        p,q=r.randrange(1,13),r.randrange(2,12); third=r.randrange(1,32-p-q+1)
        decl=f"struct B_{name} {{ unsigned x:{p}, y:{q}, z:{third}; }};"
        arg=f"const struct B_{name} *v, uint64_t k"
        lhs,rhs=r.sample(["x","y","z"],2)
        src=decl+f"\nuint64_t {name}({arg}) {{ return ((uint64_t)v->{lhs} << {s}u) {op2} ((uint64_t)v->{rhs} {op2} k); }}\n"
        return dict(name=name,family=pattern,width=64,subseed=seed,body=src,args=arg,
                    params=["&v","k"],type_decl=decl,
                    adapter=f"struct B_{name} v={{(unsigned)a,(unsigned)b,(unsigned)c}}; uint64_t k=p[(unsigned)a&31u];")
    elif pattern=="small_record":
        body=f"struct T{{U a,b,c;}} t={{{a} {op2} {k},{b},{c}}}; struct T w=t; w.b=w.a {op2} w.c; return w.b {op2} (t.b>>{s});"
    elif pattern=="record_select":
        body=f"struct T{{U a,b;}} l={{{a},{b}}}, h={{{b},{c}}}; struct T out=(l.a&{lit(1<<r.randrange(8))})?l:h; return out.b {op2} (out.a<<{s});"
    elif pattern=="indexed_load":
        body=f"unsigned i=(unsigned){a}&31u,j=(unsigned)({b}>>{s})&31u; return ((U)p[i]*{k}) {op2} (U)p[32+j];"
    elif pattern=="indexed_store":
        idx=r.randrange(8);body=f"unsigned i=(unsigned){a}&31u,j=(unsigned){b}&31u; uint32_t old=p[j]; p[i]=(uint32_t)({a} {op2} old); return (U)p[(j+{idx}u)&31u] {op2} (U)p[i];"
    elif pattern=="byte_copy":
        n=r.choice([3,5,6,7,9,10,12,15,16,24]);body=f"unsigned char *bytes=(unsigned char *)p; unsigned i=(unsigned){a}&31u,j=(unsigned){b}&31u; __builtin_memcpy(bytes+96u+j,bytes+i,{n}); return ((U)bytes[96u+j+{n-1}u]<<{s}) {op2} (U)bytes[96u+j];"
    elif pattern=="fixed_reduce":
        n=r.randrange(2,9);body=f"U acc={a}; unsigned i=(unsigned){b}&31u; for(unsigned j=0;j<{n}u;j++) acc=acc {op2} ((U)p[i+j]*{k});return acc;"
    elif pattern=="bounded_reduce":
        st=r.randrange(1,5);body=f"U acc={a}; unsigned m=(unsigned){b}&15u; for(unsigned i=0;i<m;++i)acc=(acc {op2} (U)p[(i*{st})&31u])^({c}>>{s});return acc;"
    elif pattern=="pure_helper":
        pre=f"static inline {typ} h_{name}({typ} a,{typ} b){{return (a {op2} (b<<{s})) ^ ({typ}){r.randrange(3,256)}u;}}\n"
        body=f"U t=h_{name}({a},{b});return h_{name}(t,{c}) {op2} {a};"
    else: raise AssertionError(pattern)
    all_params=[('a','x','uint64_t a'),('b','y','uint64_t b'),('c','z','uint64_t c'),('p','p','uint32_t *p')]
    params=[(p,l,t)for p,l,t in all_params if signature=='fixed' or re.search(r'\b'+l+r'\b',body)]
    args=', '.join(t for p,l,t in params)or 'void'
    defs=' '.join(f'U {l}=(U){p};'for p,l,t in params if p!='p')
    src=pre+f"uint64_t {name}({args}){{\n typedef {typ} U; {defs}\n {body}\n}}\n"
    return dict(name=name,family=pattern,width=bits,subseed=seed,body=src,
                args=args,params=[p for p,l,t in params])

def emit(out,seed,n,signature="fixed"):
    if n < 1 or n > 128:raise ValueError("per-pattern must be 1..128")
    out=Path(out);out.mkdir(exist_ok=True,parents=True)
    rows=[]
    for fam in PATTERNS:
        for i in range(n):
            key=f"{seed}:{fam}:{i}".encode()
            sub=int.from_bytes(hashlib.sha256(key).digest()[:8],"big")
            rows.append(make(fam,f"f{len(rows):04d}_{fam}",sub,signature))
    (out/'snippets.c').write_text('#include <stdint.h>\n'+'\n'.join(z['body']for z in rows))
    (out/'corpus.jsonl').write_text(''.join(json.dumps(z)+'\n'for z in rows))
    return rows
