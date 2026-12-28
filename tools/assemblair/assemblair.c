#include "assemblair.h"
#include "x64_encode.h"
#include <errno.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

/* Only dialect spelling belongs here. IAS takes the typed record directly
 * and returns bytes and relocations via the same kernel as its AT&T path. */
static const char *const regs[][16]={
    {"al","cl","dl","bl","spl","bpl","sil","dil","r8b","r9b","r10b","r11b","r12b","r13b","r14b","r15b"},
    {"ax","cx","dx","bx","sp","bp","si","di","r8w","r9w","r10w","r11w","r12w","r13w","r14w","r15w"},
    {"eax","ecx","edx","ebx","esp","ebp","esi","edi","r8d","r9d","r10d","r11d","r12d","r13d","r14d","r15d"},
    {"rax","rcx","rdx","rbx","rsp","rbp","rsi","rdi","r8","r9","r10","r11","r12","r13","r14","r15"},
};
typedef struct { const char *name;unsigned nargs;bool data; } Mnemonic;
static const Mnemonic names[]={
    [ASSEMBLAIR_MOV]={"mov",2,true},[ASSEMBLAIR_MOVABS]={"movabs",2,true},
    [ASSEMBLAIR_ADD]={"add",2,true},[ASSEMBLAIR_OR]={"or",2,true},[ASSEMBLAIR_ADC]={"adc",2,true},
    [ASSEMBLAIR_SBB]={"sbb",2,true},[ASSEMBLAIR_AND]={"and",2,true},[ASSEMBLAIR_SUB]={"sub",2,true},
    [ASSEMBLAIR_XOR]={"xor",2,true},[ASSEMBLAIR_CMP]={"cmp",2,true},[ASSEMBLAIR_TEST]={"test",2,true},
    [ASSEMBLAIR_CALL]={"call",1,false},[ASSEMBLAIR_JMP]={"jmp",1,false},
    [ASSEMBLAIR_JE]={"je",1,false},[ASSEMBLAIR_JNE]={"jne",1,false},
    [ASSEMBLAIR_RET]={"ret",0,false},[ASSEMBLAIR_NOP]={"nop",0,false},
    [ASSEMBLAIR_LEA]={"lea",2,true},
};
static bool digit(unsigned char c){return c>='0'&&c<='9';}
static bool alpha(unsigned char c){return (c>='a'&&c<='z')||(c>='A'&&c<='Z');}
static bool white(unsigned char c){return c==' '||c=='\t'||c=='\r'||c=='\n';}
static unsigned char lower(unsigned char c){return c>='A'&&c<='Z'?c+('a'-'A'):c;}
static bool equal(const char *a,const char *b,bool fold){
    for(;*a&&*b;a++,b++)if((fold?lower((unsigned char)*a):(unsigned char)*a)!=(unsigned char)*b)return false;
    return !*a&&!*b;
}
static char *trim(char *s){
    while(white((unsigned char)*s))s++;
    char *end=s+strlen(s);
    while(end>s&&white((unsigned char)end[-1]))--end;
    *end=0;
    return s;
}
static unsigned suffix_width(char c){return c=='b'?1:c=='w'?2:c=='l'?4:c=='q'?8:0;}
static bool numeric(const char *s,uint64_t *v){
    const char *p=s+(*s=='+'||*s=='-');
    if(!digit((unsigned char)*p))return false;
    unsigned base=10;
    if(p[0]=='0'&&(p[1]=='x'||p[1]=='X')){base=16;p+=2;}
    else if(p[0]=='0'&&p[1])return false; /* Octal spellings are not in the shared subset. */
    if(!*p)return false;
    for(;*p;p++)if(!digit((unsigned char)*p)&&(base!=16||lower((unsigned char)*p)<'a'||lower((unsigned char)*p)>'f'))
        return false;
    errno=0;
    char *end;
    if(*s=='-')*v=(uint64_t)strtoimax(s,&end,(int)base);
    else *v=strtoumax(s,&end,(int)base);
    return !errno&&!*end;
}
static bool sym_head(unsigned char c){return alpha(c)||c=='_'||c=='.';}
static bool sym_tail(unsigned char c){return sym_head(c)||digit(c)||c=='$';}
static bool symbol_name(const char *s){
    const char *end=memchr(s,0,ASSEMBLAIR_NAME_CAP);
    if(!end||!sym_head((unsigned char)*s)||(end==s+1&&*s=='.'))return false;
    for(const char *p=s+1;p<end;p++)if(!sym_tail((unsigned char)*p))return false;
    return true;
}
static bool symbol(const char *text,AssemblairDialect d,AssemblairSymbol *sym){
    const char *p=text;
    while(sym_tail((unsigned char)*p))p++;
    size_t n=(size_t)(p-text);
    if(n>=sizeof sym->name)return false;
    memcpy(sym->name,text,n);sym->name[n]=0;
    if(!symbol_name(sym->name))return false;
    if(d==ASSEMBLAIR_ATT&&!strncmp(p,"@PLT",4)){sym->plt=true;p+=4;}
    if(!*p)return true;
    if(*p!='+'&&*p!='-')return false;
    uint64_t bits;
    if(!numeric(p,&bits))return false;
    if(*p=='-'){
        /* Compute signed addends without host-width conversions outside int32. */
        uint64_t magnitude=UINT64_C(0)-bits;
        if(magnitude>UINT64_C(2147483648))return false;
        sym->addend=(int32_t)(-(int64_t)magnitude);
    }else{
        if(bits>INT32_MAX)return false;
        sym->addend=(int32_t)bits;
    }
    return true;
}
static bool find_gpr(const char *s,AssemblairDialect d,AssemblairOperand *out){
    if(d==ASSEMBLAIR_ATT){if(*s!='%')return false;s++;}
    for(unsigned w=0;w<4;w++)for(unsigned n=0;n<16;n++)
        if(equal(s,regs[w][n],d==ASSEMBLAIR_HOLYC_X64)){
            *out=(AssemblairOperand){.kind=ASSEMBLAIR_REGISTER,.gpr={n,1u<<w}};
            return true;
        }
    return false;
}
static bool address_gpr(const char *s,AssemblairDialect d,AssemblairMemory *m,int *number){
    AssemblairOperand r;
    if(!find_gpr(s,d,&r)||(r.gpr.width!=8&&!(m->segment&&r.gpr.width==4)))return false;
    bool addr32=r.gpr.width==4;
    if((m->base>=0||(m->index>=0&&!m->vector_index_width))&&m->addr32!=addr32)return false;
    m->addr32=addr32;
    *number=(int)r.gpr.number;
    return true;
}
static bool address_index(const char *s,AssemblairDialect d,AssemblairMemory *m){
    if(address_gpr(s,d,m,&m->index))return true;
    unsigned n,w;
    bool att=d==ASSEMBLAIR_ATT;
    if((!att||*s=='%')&&air_ias_x64_vector_register(s+att,!att,&n,&w)){
        m->index=(int)n;m->vector_index_width=(unsigned char)w;return true;
    }
    return false;
}
static bool scale_value(const char *s,unsigned *out){
    if(s[0]!='1'&&s[0]!='2'&&s[0]!='4'&&s[0]!='8')return false;
    if(s[1])return false;
    *out=(unsigned)(s[0]-'0');
    return true;
}
static bool signed_displacement(const char *s,int64_t *v,bool addr32){
    uint64_t bits;
    if(!numeric(s,&bits))return false;
    if(*s=='-'){
        uint64_t magnitude=UINT64_C(0)-bits;
        if(magnitude>UINT64_C(2147483648))return false;
        *v=-(int64_t)magnitude;
    }else{
        if(bits>INT32_MAX&&!(addr32&&bits<=UINT32_MAX))return false;
        *v=addr32?(int32_t)bits:(int64_t)bits;
    }
    return true;
}
/* Only a base/index/scale, signed constant, or plain RIP symbol + addend;
 * leave labels, relocation modifiers, address-size overrides and expressions
 * to higher-level dialect adapters. */
static bool att_memory(char *s,AssemblairMemory *m){
    char *start=strchr(s,'(');
    if(!start)return m->segment&&signed_displacement(s,&m->displacement,false);
    *start++=0;
    char *end=strchr(start,')');
    if(!end||end[1])return false;
    *end=0;
    char *index=strchr(start,',');
    if(index)*index++=0;
    char *base=trim(start),*disp=trim(s);
    if(!strcmp(base,"%rip")||(m->segment&&!strcmp(base,"%eip"))){
        if(index)return false;
        m->rip_relative=true;m->addr32=base[1]=='e';
        if(!*disp||signed_displacement(disp,&m->displacement,m->addr32))return true;
        AssemblairSymbol sym={0};
        if(!symbol(disp,ASSEMBLAIR_ATT,&sym)||sym.plt)return false;
        memcpy(m->rip_symbol,sym.name,sizeof m->rip_symbol);
        m->displacement=sym.addend;
        return true;
    }
    if(*base&&!address_gpr(base,ASSEMBLAIR_ATT,m,&m->base))return false;
    if(index){
        char *scale=strchr(index,',');
        if(scale)*scale++=0;
        if(!address_index(trim(index),ASSEMBLAIR_ATT,m))return false;
        if(scale&&!scale_value(trim(scale),&m->scale))return false;
    }
    return (m->base>=0||m->index>=0)&&(!*disp||signed_displacement(disp,&m->displacement,m->addr32));
}
/* Legacy HolyC's explicit I8/U8 through I64/U64 qualifiers size immediate
 * stores. The address subset accepts at most one base, one index and one
 * integer displacement. It never evaluates compiler/frame expressions. */
static bool unsupported_holyc_register(const char *s);
static bool holyc_memory(char *s,AssemblairMemory *m,unsigned *width){
    char *start=strchr(s,'[');
    char *seg=strchr(s,':');
    if(seg&&start&&seg<start){
        char *p=seg;
        while(p>s&&!white((unsigned char)p[-1]))--p;
        *seg=0;
        if(equal(p,"fs",true))m->segment=0x64;
        else if(equal(p,"gs",true))m->segment=0x65;
        else return false;
        /* Remove the segment selector, retaining any I/U size qualifier. */
        memmove(p,seg+1,strlen(seg+1)+1);
        start=strchr(s,'[');
    }
    if(!start)return false;
    *start++=0;
    char *end=strchr(start,']');
    if(!end||end[1])return false;
    *end=0;
    char *qual=trim(s);
    if(*qual){
        if(equal(qual,"u8",true)||equal(qual,"i8",true))*width=1;
        else if(equal(qual,"u16",true)||equal(qual,"i16",true))*width=2;
        else if(equal(qual,"u32",true)||equal(qual,"i32",true))*width=4;
        else if(equal(qual,"u64",true)||equal(qual,"i64",true))*width=8;
        else return false;
    }
    char sign='+',*p=trim(start);
    if((lower((unsigned char)p[0])=='r'||(m->segment&&lower((unsigned char)p[0])=='e'))&&lower((unsigned char)p[1])=='i'&&
       lower((unsigned char)p[2])=='p'&&!sym_tail((unsigned char)p[3])){
        m->addr32=lower((unsigned char)p[0])=='e';
        p=trim(p+3);
        if(m->segment&&!*p){m->rip_relative=true;return true;}
        if(*p!='+')return false;
        p=trim(p+1);
        if(!*p)return false;
        char *sep=p;
        while(*sep&&*sep!='+'&&*sep!='-')sep++;
        char next=*sep;
        *sep=0;
        char *sym=trim(p);
        AssemblairOperand r;
        if(!*sym||strlen(sym)>=sizeof m->rip_symbol||!symbol_name(sym)||
           find_gpr(sym,ASSEMBLAIR_HOLYC_X64,&r)||unsupported_holyc_register(sym))
            return false;
        int64_t addend=0;
        if(next){
            char *disp=trim(sep+1);
            uint64_t magnitude;
            uint64_t max=next=='-'?UINT64_C(2147483648):INT32_MAX;
            if(!*disp||strpbrk(disp,"+-")||!numeric(disp,&magnitude)||magnitude>max)
                return false;
            addend=next=='-'?-(int64_t)magnitude:(int64_t)magnitude;
        }
        m->rip_relative=true;
        memcpy(m->rip_symbol,sym,strlen(sym)+1);
        m->displacement=addend;
        return true;
    }
    bool seen_disp=false;
    if(*p=='+'||*p=='-')sign=*p++;
    for(;;){
        char *sep=p;
        while(*sep&&*sep!='+'&&*sep!='-')sep++;
        char next=*sep;
        *sep=0;
        char *term=trim(p),*scale=strchr(term,'*');
        if(!*term)return false;
        int n;
        if(scale){
            *scale++=0;
            if(sign!='+'||m->index>=0||
               !address_index(trim(term),ASSEMBLAIR_HOLYC_X64,m)||
               !scale_value(trim(scale),&m->scale))return false;
        }else if(address_gpr(term,ASSEMBLAIR_HOLYC_X64,m,&n)){
            if(sign!='+')return false;
            if(m->base<0)m->base=n;
            else if(m->index<0)m->index=n;
            else return false;
        }else{
            uint64_t magnitude;
            uint64_t max=sign=='-'?UINT64_C(2147483648):INT32_MAX;
            if(seen_disp||!numeric(term,&magnitude)||magnitude>max)return false;
            seen_disp=true;
            m->displacement=sign=='-'?-(int64_t)magnitude:(int64_t)magnitude;
        }
        if(!next)break;
        sign=next;p=sep+1;
    }
    return m->base>=0||m->index>=0||(m->segment&&seen_disp);
}
static bool data_operand(char *s,AssemblairDialect d,bool allow_mem,bool allow_imm,
                         AssemblairDispWidth disp,AssemblairOperand *out,unsigned *width){
    if(find_gpr(s,d,out)){*width=out->gpr.width;return true;}
    bool attseg=d==ASSEMBLAIR_ATT&&(!strncmp(s,"%fs:",4)||!strncmp(s,"%gs:",4));
    if(allow_mem&&(attseg||strchr(s,d==ASSEMBLAIR_ATT?'(':'['))){
        AssemblairMemory m={.base=-1,.index=-1,.scale=1,.disp_width=disp};
        if(attseg){m.segment=s[1]=='f'?0x64:0x65;s=trim(s+4);}
        if(!(d==ASSEMBLAIR_ATT?att_memory(s,&m):holyc_memory(s,&m,width)))return false;
        *out=(AssemblairOperand){.kind=ASSEMBLAIR_MEMORY,.memory=m};
        return true;
    }
    if(!allow_imm)return false;
    if(d==ASSEMBLAIR_ATT){if(*s!='$')return false;s++;}
    out->kind=ASSEMBLAIR_IMMEDIATE;
    return numeric(s,&out->immediate);
}
static bool vector_operand(char *text,AssemblairDialect d,AssemblairDispWidth disp,
                        AssemblairOperand *arg,unsigned *width){
    bool att=d==ASSEMBLAIR_ATT;
    const char *mm=text+att;
    if((!att||*text=='%')&&lower((unsigned char)mm[0])=='m'&&lower((unsigned char)mm[1])=='m'&&
       mm[2]>='0'&&mm[2]<='7'&&!mm[3]){
        *arg=(AssemblairOperand){.kind=ASSEMBLAIR_MMX_REGISTER,.gpr={(unsigned)(mm[2]-'0'),0}};
        return true;
    }
    if((!att||*text=='%') && (att?text[1]=='k':lower((unsigned char)text[0])=='k') &&
       text[att+1]>='0' && text[att+1]<='7' && !text[att+2]){
        *arg=(AssemblairOperand){.kind=ASSEMBLAIR_MASK_REGISTER,.gpr={(unsigned)(text[att+1]-'0'),0}};
        return true;
    }
    if((!att||*text=='%')&&
       air_ias_x64_vector_register(text+att,!att,&arg->vec.number,&arg->vec.width)){
        arg->kind=ASSEMBLAIR_VECTOR;
        if(!*width)*width=arg->vec.width;
        return true;
    }
    if(find_gpr(text,d,arg))return true; /* The selected vector form checks this field's exact width. */
    unsigned qualifier=0;
    /* Scalar HolyC size qualifiers cannot stand for a vector memory form. */
    return data_operand(text,d,true,true,disp,arg,&qualifier)&&!qualifier;
}
static bool unsupported_holyc_register(const char *s){
    static const char *const exact[]={"ah","ch","dh","bh","rip","eip","ip","cs","ds","es","ss","fs","gs","st"};
    static const char *const numbered[]={"xmm","ymm","zmm","mm","st","cr","dr","tr","bnd","k","tmm"};
    for(size_t j=0;j<sizeof exact/sizeof *exact;j++)if(equal(s,exact[j],true))return true;
    for(size_t j=0;j<sizeof numbered/sizeof *numbered;j++){
        const char *q=numbered[j],*p=s;
        while(*q&&lower((unsigned char)*p)==(unsigned char)*q){p++;q++;}
        if(*q||!digit((unsigned char)*p))continue;
        while(digit((unsigned char)*p))p++;
        if(!*p)return true;
    }
    return false;
}
static bool parse_mnemonic(const char *s,AssemblairDialect d,AssemblairInsn *i){
    bool fold=d==ASSEMBLAIR_HOLYC_X64;
    if(equal(s,"jz",fold)){i->opcode=ASSEMBLAIR_JE;return true;}
    if(equal(s,"jnz",fold)){i->opcode=ASSEMBLAIR_JNE;return true;}
    if(!fold){
        if(!strcmp(s,"callq")){i->opcode=ASSEMBLAIR_CALL;return true;}
        if(!strcmp(s,"jmpq")){i->opcode=ASSEMBLAIR_JMP;return true;}
        if(!strcmp(s,"retq")){i->opcode=ASSEMBLAIR_RET;return true;}
    }
    for(unsigned j=0;j<sizeof names/sizeof *names;j++){
        const Mnemonic *m=&names[j];
        if(fold&&j==ASSEMBLAIR_MOVABS)continue;
        if(equal(s,m->name,fold)){i->opcode=(AssemblairOpcode)j;return true;}
        if(fold||!m->data)continue;
        size_t n=strlen(m->name);
        if(!strncmp(s,m->name,n)&&s[n]&&!s[n+1]&&(i->width=suffix_width(s[n]))){
            i->opcode=(AssemblairOpcode)j;
            return true;
        }
    }
    return false;
}
static AssemblairStatus parse_form(AssemblairDialect d,const char *line,AssemblairInsn *out,bool catalog){
    if(!line||!out||(d!=ASSEMBLAIR_ATT&&d!=ASSEMBLAIR_HOLYC_X64))return ASSEMBLAIR_BAD_INPUT;
    char buf[1024];size_t len=strlen(line);
    if(len>=sizeof buf)return ASSEMBLAIR_UNSUPPORTED;
    memcpy(buf,line,len+1);
    /* Do not accept a second statement after a line ending, even inside a
       comment; the caller owns framing and any instruction source mapping. */
    char *end=strpbrk(buf,"\r\n");
    if(end){for(char *p=end;*p;p++)if(!white((unsigned char)*p))return ASSEMBLAIR_BAD_INPUT;*end=0;}
    char *comment=d==ASSEMBLAIR_ATT?strchr(buf,'#'):strstr(buf,"//");
    if(comment)*comment=0;
    char *m=trim(buf);
    if(d==ASSEMBLAIR_HOLYC_X64){
        size_t n=strlen(m);
        if(n&&m[n-1]==';')m[n-1]=0;
    }
    if(strchr(m,';'))return ASSEMBLAIR_UNSUPPORTED;
    AssemblairDispWidth disp=ASSEMBLAIR_DISP_AUTO;
    if(d==ASSEMBLAIR_ATT&&*m=='{'){
        if(!strncmp(m,"{disp8}",7)&&white((unsigned char)m[7])){
            disp=ASSEMBLAIR_DISP8;m=trim(m+7);
        }else if(!strncmp(m,"{disp32}",8)&&white((unsigned char)m[8])){
            disp=ASSEMBLAIR_DISP32;m=trim(m+8);
        }else return ASSEMBLAIR_UNSUPPORTED;
    }
    char *p=m;
    while(*p&&!white((unsigned char)*p))p++;
    if(*p)*p++=0;
    AssemblairInsn i={0};if(!*m)return ASSEMBLAIR_BAD_INPUT;
    bool vex=false;
    if(catalog || !parse_mnemonic(m,d,&i)){
        if(catalog && !air_x64_header_form(m,d==ASSEMBLAIR_HOLYC_X64))return ASSEMBLAIR_UNSUPPORTED;
        i.vector_form=air_x64_mask_form(m,d==ASSEMBLAIR_HOLYC_X64);
        if(!i.vector_form&&!air_ias_x64_vector_form(m,0,d==ASSEMBLAIR_HOLYC_X64)&&!air_x64_header_form(m,d==ASSEMBLAIR_HOLYC_X64))return ASSEMBLAIR_UNSUPPORTED;
        vex=true;
        i.opcode=i.vector_form?ASSEMBLAIR_MASK_INSN:ASSEMBLAIR_VECTOR_INSN;
    }
    char *tokens[4]={0};
    p=trim(p);
    if(*p)for(;;){

        char open=d==ASSEMBLAIR_ATT?'(':'[',close=d==ASSEMBLAIR_ATT?')':']';
        char *sep=p;bool inner=false;
        for(;*sep;sep++){
            if(*sep==','&&!inner)break;
            if(*sep==open){if(inner)return ASSEMBLAIR_BAD_INPUT;inner=true;}
            if(*sep==close){if(!inner)return ASSEMBLAIR_BAD_INPUT;inner=false;}
        }
        if(inner)return ASSEMBLAIR_BAD_INPUT;
        bool more=*sep!=0;
        if(more)*sep=0;
        p=trim(p);
        unsigned round=vex?air_x64_round_mode(p):0;
        if(round){
            if(i.round_mode||(d==ASSEMBLAIR_ATT?(!more||i.count>1||(!i.count&&*trim(sep+1)=='$')||
                (i.count==1&&tokens[0][0]!='$'&&strncmp(m,"vcvtsi2",7)&&strncmp(m,"vcvtusi2",8))):more))
                return ASSEMBLAIR_BAD_INPUT;
            i.round_mode=round;
            if(!more)break;
            p=sep+1;continue;
        }
        if(i.count==(vex?4u:2u))return ASSEMBLAIR_BAD_INPUT;
        tokens[i.count++]=p;
        if(!*tokens[i.count-1])return ASSEMBLAIR_BAD_INPUT;
        if(!more)break;
        p=sep+1;
    }
    if(vex){
        bool memory=false;
        for(unsigned j=0;j<i.count;++j){
            unsigned source=d==ASSEMBLAIR_ATT?i.count-1-j:j;
            if(!air_ias_x64_vector_decorate(tokens[source],d==ASSEMBLAIR_ATT,j,&i)||
               !vector_operand(tokens[source],d,disp,i.arg+j,&i.width))return ASSEMBLAIR_UNSUPPORTED;
            memory|=i.arg[j].kind==ASSEMBLAIR_MEMORY;
        }
        if(!memory&&disp!=ASSEMBLAIR_DISP_AUTO)return ASSEMBLAIR_BAD_INPUT;
        if(!catalog && i.opcode!=ASSEMBLAIR_MASK_INSN && !i.round_mode)i.vector_form=air_ias_x64_select_vector_form(m,d==ASSEMBLAIR_HOLYC_X64,&i);
        if(i.opcode!=ASSEMBLAIR_MASK_INSN&&!i.vector_form){
            i.opcode=ASSEMBLAIR_HEADER_INSN;
            i.vector_form=air_x64_select_header_form(m,d==ASSEMBLAIR_HOLYC_X64,&i);
        }
        if(!air_ias_x64_typed_shape(&i))return ASSEMBLAIR_BAD_INPUT;
        *out=i;
        return ASSEMBLAIR_OK;
    }
    const Mnemonic *mn=&names[i.opcode];
    if(i.count!=mn->nargs)return ASSEMBLAIR_BAD_INPUT;
    if(mn->data){
        char *dst=tokens[d==ASSEMBLAIR_ATT?1:0],*src=tokens[d==ASSEMBLAIR_ATT?0:1];
        bool mov=i.opcode==ASSEMBLAIR_MOV,lea=i.opcode==ASSEMBLAIR_LEA;
        unsigned dw=0,sw=0;
        if(!data_operand(dst,d,mov,false,disp,i.arg,&dw)||
           !data_operand(src,d,mov||lea,!lea,disp,i.arg+1,&sw))return ASSEMBLAIR_UNSUPPORTED;
        if(disp!=ASSEMBLAIR_DISP_AUTO&&i.arg[0].kind!=ASSEMBLAIR_MEMORY&&i.arg[1].kind!=ASSEMBLAIR_MEMORY)
            return ASSEMBLAIR_BAD_INPUT;
        if(!i.width)i.width=dw?dw:sw;
        if(!i.width||(dw&&i.width!=dw)||(sw&&i.width!=sw))return ASSEMBLAIR_BAD_INPUT;
    }else if(disp!=ASSEMBLAIR_DISP_AUTO)return ASSEMBLAIR_BAD_INPUT;
    else if(i.count){
        /* Recognized register spellings are not external symbols in this
         * subset; indirect branches intentionally await an operand kind. */
        AssemblairOperand r;
        if(find_gpr(tokens[0],d,&r)||(d==ASSEMBLAIR_HOLYC_X64&&unsupported_holyc_register(tokens[0]))||
           !symbol(tokens[0],d,&i.arg[0].symbol))return ASSEMBLAIR_UNSUPPORTED;
        i.arg[0].kind=ASSEMBLAIR_SYMBOL;
    }
    if(!air_ias_x64_typed_shape(&i))return ASSEMBLAIR_BAD_INPUT;
    *out=i;
    return ASSEMBLAIR_OK;
}

AssemblairStatus assemblair_parse(AssemblairDialect d,const char *line,AssemblairInsn *out){
    AssemblairStatus status=parse_form(d,line,out,false);
    if(status==ASSEMBLAIR_OK){
        if(out->opcode==ASSEMBLAIR_VECTOR_INSN){
            AirIasX64Insn first,second;
            AssemblairInsn alt;
            /* A sparse historical catalog must not introduce an AVX-512
               requirement when the architectural AVX/AVX2 form suffices. */
            if(air_ias_x64_encode_typed(out,&first)==1 && first.bytes[air_x64_legacy_prefix_count(&first)]==0x62 &&
               parse_form(d,line,&alt,true)==ASSEMBLAIR_OK &&
               air_ias_x64_encode_typed(&alt,&second)==1 &&
               (second.bytes[air_x64_legacy_prefix_count(&second)]==0xc4 || second.bytes[air_x64_legacy_prefix_count(&second)]==0xc5))*out=alt;
        }
        return status;
    }
    return parse_form(d,line,out,true)==ASSEMBLAIR_OK?ASSEMBLAIR_OK:status;
}

AssemblairStatus assemblair_from_holyc_operands(const char *mnemonic, unsigned width,
        unsigned count,const AssemblairOperand *args,AssemblairInsn *out){
    if(!mnemonic||!out||(count&&!args)||count>2)return ASSEMBLAIR_BAD_INPUT;
    AssemblairInsn i={0};
    if(!parse_mnemonic(mnemonic,ASSEMBLAIR_HOLYC_X64,&i))return ASSEMBLAIR_UNSUPPORTED;
    i.width=width;i.count=count;
    if(count)memcpy(i.arg,args,count*sizeof *args);
    if(!air_ias_x64_typed_shape(&i))return ASSEMBLAIR_BAD_INPUT;
    *out=i;
    return ASSEMBLAIR_OK;
}

AssemblairStatus assemblair_encode(const AssemblairInsn *i,AssemblairCode *out){
    if(!out)return ASSEMBLAIR_BAD_INPUT;
    AirIasX64Insn encoded;
    int status=air_ias_x64_encode_typed(i,&encoded);
    if(status!=1)return status<0?ASSEMBLAIR_BAD_INPUT:ASSEMBLAIR_UNSUPPORTED;
    if(!encoded.size||encoded.size>sizeof out->bytes)return ASSEMBLAIR_UNSUPPORTED;
    AssemblairCode code={.size=encoded.size};
    memcpy(code.bytes,encoded.bytes,encoded.size);
    if(encoded.fixup_kind){
        if(encoded.fixup_kind==AIR_X64_PC32)code.fixup.kind=ASSEMBLAIR_PC_REL32;
        else if(encoded.fixup_kind==AIR_X64_PLT32)code.fixup.kind=ASSEMBLAIR_PLT_REL32;
        else return ASSEMBLAIR_UNSUPPORTED;
        if(encoded.size<4||encoded.reloc_offset>encoded.size-4||!symbol_name(encoded.symbol))
            return ASSEMBLAIR_BAD_INPUT;
        code.fixup.offset=encoded.reloc_offset;
        code.fixup.addend=encoded.addend;
        memcpy(code.fixup.symbol,encoded.symbol,sizeof code.fixup.symbol);
    }
    *out=code;
    return ASSEMBLAIR_OK;
}
