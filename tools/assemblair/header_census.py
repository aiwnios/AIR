"""Audit literal intrinsic inline-asm recipes at fixed legal operand placements.
This is assembly coverage, not execution of all public C intrinsic names.
"""
import argparse, ctypes, re, subprocess as sp, tempfile
from pathlib import Path
from collections import Counter, defaultdict
HERE=Path(__file__).resolve().parent
HEADERS=HERE.parents[1]/"c23/frontend/include"
class Encoding(ctypes.Structure):
    _fields_=[("buf",ctypes.c_ubyte*15),("size",ctypes.c_uint),("fix",ctypes.c_int),
              ("offset",ctypes.c_uint),("addend",ctypes.c_longlong),("symbol",ctypes.c_char*256)]
def ias(wd,src):
    lib=wd/"encoder.so"
    sp.run(["cc","-O2","-shared","-fPIC",src/"ias_x64.c",src/"x64_encode.c","-o",lib],check=True)
    fn=ctypes.CDLL(str(lib)).air_ias_x64_encode
    fn.argtypes=(ctypes.c_char_p,ctypes.POINTER(Encoding))
    def handle(ins):
        out=Encoding(); r=fn(ins.encode(),ctypes.byref(out))
        return bytes(out.buf[:out.size]) if r==1 else None
    return handle
def recipes():
    refs=defaultdict(set); unexpanded=set()
    for path in sorted(HEADERS.glob("*.h")):
        for line in path.read_text().splitlines():
            name=re.match(r'#define\s+(\w+)',line)
            for tmpl,rest in re.findall(r'__asm__\s*(?:volatile\s*)?\(\s*"([^"]+)"\s*:([^;]*?)\)\s*;',line):
                # Constraints, not textual argument position, distinguish immediate,
                # memory and GPR slots. No guessing where a constraint is unknown.
                cons=re.findall(r'"([=+&]*[rimxq])"\s*\(\s*(\w*)',rest)
                sizes={}
                for decl in re.finditer(r'\b__m(128|256|512)[a-z]*\s+(\w+)(?:\s*=\s*\(\w+\)\s*,\s*(\w+)\s*=)?',line):
                    for ident in decl.groups()[1:]:
                        if ident:sizes[ident]=int(decl[1])
                def sub(m):
                    modifier=m[1]; ix=int(m[2])
                    if ix>=len(cons): raise ValueError
                    constraint,ident=cons[ix]; c=constraint[-1]
                    if c=="m":return "-64(%r13)"
                    if c=="i":return "4" if modifier=="c" else "$3"
                    if c in ("r","q"):return {"b":"%r9b","w":"%r9w","k":"%r9d","q":"%r9","":"%r9"}[modifier]
                    if c=="x":return "%"+{128:"xmm",256:"ymm",512:"zmm"}[sizes.get(ident,128)]+str(3+ix)
                    raise ValueError
                label=name[1] if name else path.name
                for ins in tmpl.split(";"):
                    ins=ins.strip()
                    if not ins:continue
                    try:ins=re.sub(r'(?<!%)%([bkwqc]?)(\d+)',sub,ins)
                    except (ValueError,KeyError):unexpanded.add((label,ins));continue
                    ins=ins.replace('%%','%').replace('%{','{').replace('%}','}')
                    refs[ins].add(label)
    return refs,unexpanded
def gas(wd,strings):
    source=wd/"rows.s";source.write_text("\n".join(strings)+"\n")
    p=sp.run(["as","--64","--listing-lhs-width=8","-al","-o",wd/"oracle.o",source],text=True,capture_output=True)
    errs={int(n)-1 for n in re.findall(r':(\d+): Error:',p.stderr)}
    # GAS can flag a bad instruction yet produce listing bytes for the other lines.
    rows={}
    for line in p.stdout.splitlines():
        m=re.match(r'^\s*(\d+)\s+(?:[0-9a-fA-F]+|\?+)\s+((?:[\da-fA-F]{2}\s*)+)\t',line)
        if m and int(m[1])-1 not in errs: rows[int(m[1])-1]=bytes.fromhex(m[2])
    return rows
def audit(strings,fn,wd):
    gold=gas(wd,strings); categories=defaultdict(list)
    for n,ins in enumerate(strings):
        pt=fn(ins); gt=gold.get(n)
        k="gas-rejected" if gt is None else "unsupported" if pt is None else "different" if pt!=gt else "exact"
        categories[k].append((ins,gt,pt))
    return categories
def holyc_statement(ins):
    """Render the tested placeholder dialect only, not a general translator."""
    parts=ins.split(maxsplit=1)
    if len(parts)==1:return ins
    ops=re.split(r",(?![^()]*\))",parts[1])
    rounds=[];arguments=[]
    for op in ops:
        if op.strip() in ('{rn-sae}','{rd-sae}','{ru-sae}','{rz-sae}','{sae}'):
            rounds.append(op.strip());continue
        def mem(match):
            disp,base,idx,scale=match.groups()
            terms=base or ""
            if idx:terms+="+"+idx+"*"+(scale or "1")
            if disp and int(disp):terms+=f"{int(disp):+d}"
            return "["+terms+"]"
        op=re.sub(r"(-?\d+)?\((%\w+)?(?:,(%\w+)(?:,([1248]))?)?\)",mem,op.strip())
        arguments.append(op.replace('%','').replace('$',''))
    mnemonic=parts[0];args=arguments[::-1]+rounds
    if re.fullmatch(r"(?:mov|and|xor|or|add|sub|cmp|test)[bwlq]",mnemonic) and not re.search(r"%[xyz]?mm",ins):
        if args and args[0].startswith("[") and len(args)==2 and re.fullmatch(r"-?\d+",args[1]):
            args[0]={"b":"U8","w":"U16","l":"U32","q":"U64"}[mnemonic[-1]]+args[0]
        mnemonic=mnemonic[:-1]
    return mnemonic+" "+",".join(args)

def check_tools(wd,strings,rows,stand,aircc,llvm):
    assembly=wd/"all.s";assembly.write_text(".text\n"+"\n".join(strings)+"\n")
    gold=b"".join(rows)
    def run(*cmd):sp.run(cmd,cwd=wd,check=True)
    def check_object(path):
        dest=wd/(path.name+".text")
        run("objcopy","-O","binary","-j",".text",path,dest)
        assert dest.read_bytes()==gold,path
    if llvm:
        obj=wd/"llvm.o";run(llvm,"-triple","x86_64-pc-linux-gnu","-filetype=obj",assembly,"-o",obj);check_object(obj)
    if aircc:
        obj=wd/"air.o";run(aircc,"--air-as=/bin/false","-fintegrated-as","-c",assembly,"-o",obj);check_object(obj)
    if stand:
        for dialect in ("att","holyc"):
            src=wd/(dialect+".s");src.write_text("\n".join(strings if dialect=="att" else map(holyc_statement,strings))+"\n")
            raw=wd/(dialect+".raw");run(stand,dialect,src,"-o",raw)
            if raw.read_bytes()!=gold:
                data=raw.read_bytes();pos=0
                for stmt,bs in zip(strings,rows):
                    if bs!=data[pos:pos+len(bs)]:raise ValueError((dialect,stmt,holyc_statement(stmt),pos))
                    pos+=len(bs)
                raise ValueError(f"{dialect} trailing bytes")
        obj=wd/"elf.o";run(stand,"att",assembly,"--gas","-o",obj);check_object(obj)
def main():
    p=argparse.ArgumentParser();p.add_argument("--source",type=Path,default=HERE);p.add_argument("--report",type=Path)
    p.add_argument("--check",action="store_true",help="require every literal to match GNU as, with no excluded operands")
    p.add_argument("--assemblair",type=Path);p.add_argument("--aircc",type=Path)
    p.add_argument("--llvm-mc",help="optional independent bulk object oracle")
    opt=p.parse_args()
    with tempfile.TemporaryDirectory() as d:
        wd=Path(d);refs,unexpanded=recipes();fn=ias(wd,opt.source)
        categories=audit(sorted(refs),fn,wd)
        print(f"{len(refs)} unique literal instruction placements; {len(unexpanded)} excluded unresolved substitutions.")
        for k,v in sorted(categories.items()):print(k,len(v),len({ins.split()[0] for ins,_,_ in v}),"mnemonics")
        broken=set().union(*(refs[s] for k,v in categories.items() if k!="exact" for s,_,_ in v))
        names=set().union(*refs.values()); print(f"all scanned placements exact: {len(names-broken)}/{len(names)} enclosing macro/file labels")
        if opt.report:
            opt.report.write_text("\n".join(f"{k}\t{s}\t{g.hex() if g else '-'}\t{o.hex() if o else '-'}" for k,v in sorted(categories.items()) for s,g,o in v)+"\n")
        if opt.check or opt.assemblair or opt.aircc or opt.llvm_mc:
            if unexpanded or len(categories["exact"])!=len(refs):raise SystemExit("header encoding mismatch")
            exact=categories["exact"]
            check_tools(wd,[v[0] for v in exact],[v[1] for v in exact],
                        opt.assemblair and opt.assemblair.resolve(),opt.aircc and opt.aircc.resolve(),opt.llvm_mc)
if __name__=="__main__":main()
