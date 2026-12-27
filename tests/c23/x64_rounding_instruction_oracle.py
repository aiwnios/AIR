"""Independent Intel instruction oracle for known Clang 19 lowering differences.

Select documented arithmetic operands, masking and rounding manually; this
module intentionally imports nothing from the AIR instruction generators.
The normal raw compiler comparison remains available to reveal discrepancies.
"""
import re
def body(name,rt,mode):
    # Explicit all-form reference using register constraints, independently
    # allocated by the oracle compiler (AIR uses fixed, separately loaded regs).
    # FMA213 uses the first argument for upper scalar bits; mask3 uses its
    # addend as the old destination, which requires the 231 encoding.
    v=re.fullmatch(r'_mm(?:512)?_(?:(mask|maskz|mask3)_)?(fmsubadd|fmsub|fnmadd|fnmsub)_round_(ss|sd|ps|pd)',name)
    if v:
        m,op,lane=v.groups();k=0 if m=='maskz' else 1 if m=='mask' else 3 if m=='mask3' else None
        values=[f'x{i}' for i in range(3+int(k is not None)) if i!=k];a,b,c=values
        pred='%{%[mask]%}'+('%{z%}' if m=='maskz' else '') if m else ''
        rc={4:'',8:'%{rn-sae%},',9:'%{rd-sae%},',10:'%{ru-sae%},',11:'%{rz-sae%},'}[mode]
        init,one,two,enc=(c,a,b,'231') if m=='mask3' else (a,b,c,'213')
        ins='v'+op+enc+lane+' '+rc+'%[two],%[one],%[dst]'+pred
        maskarg=', [mask]"Yk"((__mmask16)x'+str(k)+')' if m else ''
        return f'{rt} r={init};__asm__ volatile ("{ins}" : [dst]"+&v"(r) : [one]"v"({one}),[two]"v"({two})'+maskarg+');'
    cv=re.fullmatch(r'_mm512_(?:(mask|maskz)_)?cvtps_ph',name)
    if cv:
        m=cv[1];k=0 if m=='maskz' else 1;src='x'+str(k+1) if m else 'x0';init='x0' if m=='mask' else f'({rt}){{0}}'
        pred='%{%[mask]%}'+('%{z%}' if m=='maskz' else '') if m else ''
        maskarg=',[mask]"Yk"((__mmask16)x'+str(k)+')' if m else ''
        ins='vcvtps2ph $'+str(mode)+','+('%{sae%},' if mode&8 else '')+'%[src],%[dst]'+pred
        return f'{rt} r={init};__asm__ volatile ("{ins}" : [dst]"+&v"(r) : [src]"v"({src})'+maskarg+');'
    f=re.fullmatch(r'_mm(?:512)?_(mask|maskz|mask3)_(f(?:n?madd|n?msub))_round_(sd|ss|pd|ps)',name)
    s=re.fullmatch(r'_mm(?:512)?_(mask|maskz)_sqrt_round_(sd|ss|pd|ps)',name)
    c=re.fullmatch(r'_mm512_(?:(mask|maskz)_)?cvt_round(ph_ps|ps_ph|epu64_ps|epu64_pd)',name)
    if not(f or s or c):return None
    mask=(f or s or c)[1]
    if c and c[2].startswith('epu64') and mask!='maskz':return None
    if c and c[2]=='ph_ps' and not mask:return None
    rc='%{'+{8:'rn',9:'rd',10:'ru',11:'rz'}.get(mode,'rn')+'-sae%}, ' if mode in (8,9,10,11) else ''
    pred='%{%[k]%}' if mask else ''
    if mask=='maskz':pred+='%{z%}'
    init=f'({rt}){{0}}';inputs=[]
    def operand(n,x,cl='v'):inputs.append(f'[{n}] "{cl}"({x})')
    if f:
        op='v'+f[2];typ=f[3]
        if mask=='mask3':
            k=3; init='x2'; operand('a','x0');operand('b','x1')
            template=f'{op}231{typ} {rc}%[b],%[a],%[d]{pred}'
        else:
            k=0 if mask=='maskz' else 1; init='x1' if k==0 else 'x0';operand('b','x2');operand('c','x3')
            template=f'{op}213{typ} {rc}%[c],%[b],%[d]{pred}'
    elif s:
        k=0 if mask=='maskz' else 1
        if mask=='mask': init='x0'
        scalar=s[2].startswith('s')
        if scalar:operand('hi','x'+str(k+1))
        operand('v','x'+str(k+1+int(scalar)))
        template='vsqrt'+s[2]+' '+rc+'%[v],'+('%[hi],' if scalar else '')+'%[d]'+pred
    else:
        k=0 if mask=='maskz' else 1 if mask else -1
        if mask=='mask':init='x0'
        operand('v','x'+str(k+1))
        if c[2]=='ps_ph':
            # VCVTPS2PH's imm[2:0] controls rounding. Suppression is
            # EVEX.b, not bit 3 of the instruction's immediate.
            template='vcvtps2ph $'+str(mode&7)+','+('%{sae%},' if mode&8 else '')+'%[v],%[d]'+pred
        elif c[2]=='ph_ps':
            template='vcvtph2ps '+('%{sae%},' if mode==8 else '')+'%[v],%[d]'+pred
        else:template='vcvtuqq2'+c[2].split('_')[1]+' '+rc+'%[v],%[d]'+pred
    if mask:operand('k','(__mmask16)x'+str(k),'Yk')
    return f'{rt} r={init};__asm__ volatile ("{template}":[d]"+&v"(r):'+','.join(inputs)+');'
