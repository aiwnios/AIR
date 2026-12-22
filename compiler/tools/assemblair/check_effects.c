#include "assemblair.h"
#include "effects.h"
#include <stdio.h>
#include <string.h>

#define CHECK(expr) do { if(!(expr)){fprintf(stderr,"%s:%d: %s\n",__FILE__,__LINE__,#expr);return 1;} } while(0)
#define G(n) (1u<<(n))
#define ALL ASSEMBLAIR_STATUS_FLAGS
#define CF ASSEMBLAIR_FLAG_CF
#define ZF ASSEMBLAIR_FLAG_ZF
#define DATA(rd,wr,addr,flr,flw,memr,memw) \
    {.gpr_read=(rd),.gpr_write=(wr),.address_gpr_read=(addr),.flags_read=(flr),.flags_write=(flw), \
     .memory_read=(memr),.memory_write=(memw),.flow=ASSEMBLAIR_FLOW_NEXT}
#define OPAQUE(ctl,addr,vol) \
    {.gpr_read=UINT16_MAX,.gpr_write=UINT16_MAX,.address_gpr_read=(addr),.flags_read=ALL,.flags_write=ALL, \
     .memory_read=true,.memory_write=true,.opaque=true,.asm_volatile=(vol),.flow=(ctl)}

typedef struct {
    const char *att,*holyc;
    AssemblairEffects expected;
} Case;

static bool equal(AssemblairEffects a,AssemblairEffects b){
    return a.gpr_read==b.gpr_read&&a.gpr_write==b.gpr_write&&a.address_gpr_read==b.address_gpr_read&&
           a.flags_read==b.flags_read&&a.flags_write==b.flags_write&&
           a.memory_read==b.memory_read&&a.memory_write==b.memory_write&&
           a.opaque==b.opaque&&a.asm_volatile==b.asm_volatile&&a.flow==b.flow;
}

static bool summarize(AssemblairDialect d,const char *s,AssemblairEffects *e){
    AssemblairInsn insn;
    return assemblair_parse(d,s,&insn)==ASSEMBLAIR_OK&&assemblair_effects(&insn,e);
}

static int cases(void){
    static const Case table[]={
        {"movb %dil,%al", "MOV AL,DIL", DATA(G(7)|G(0),G(0),0,0,0,0,0)},
        {"movw %ax,%r8w", "MOV R8W,AX", DATA(G(0)|G(8),G(8),0,0,0,0,0)},
        {"movl %eax,%edi", "MOV EDI,EAX", DATA(G(0),G(7),0,0,0,0,0)},
        {"movq %r11,%rax", "MOV RAX,R11", DATA(G(11),G(0),0,0,0,0,0)},
        {"movabsq $0x1122334455667788,%r10", "MOV R10,0x1122334455667788", DATA(0,G(10),0,0,0,0,0)},
        {"movb (%rdi),%spl", "MOV SPL,[RDI]", DATA(G(7)|G(4),G(4),G(7),0,0,1,0)},
        {"movl (%rdi),%esp", "MOV ESP,[RDI]", DATA(G(7),G(4),G(7),0,0,1,0)},
        {"movq %r10,8(%r12,%r9,2)", "MOV [R12+R9*2+8],R10", DATA(G(10)|G(12)|G(9),0,G(12)|G(9),0,0,0,1)},
        {"movq %rcx,(%rcx)", "MOV [RCX],RCX", DATA(G(1),0,G(1),0,0,0,1)},
        {"{disp32} movl $3,0(%rdi)", "MOV U32 [RDI],3", DATA(G(7),0,G(7),0,0,0,1)},
        {"movq symbol+7(%rip),%r15", NULL, DATA(0,G(15),0,0,0,1,0)},
        {"movq $1,symbol-5(%rip)", NULL, DATA(0,0,0,0,0,0,1)},
        {"leaq -8(%rbx,%r12,4),%r12", "LEA R12,[RBX+R12*4-8]", DATA(G(3)|G(12),G(12),G(3)|G(12),0,0,0,0)},
        {"leaw (%rbx),%ax", "LEA AX,[RBX]", DATA(G(3)|G(0),G(0),G(3),0,0,0,0)},
        {"leaq symbol(%rip),%r10", NULL, DATA(0,G(10),0,0,0,0,0)},
        {"addq %r11,%r10", "ADD R10,R11", DATA(G(11)|G(10),G(10),0,0,ALL,0,0)},
        {"orl %ecx,%edx", "OR EDX,ECX", DATA(G(1)|G(2),G(2),0,0,ALL,0,0)},
        {"adcq $1,%r11", "ADC R11,1", DATA(G(11),G(11),0,CF,ALL,0,0)},
        {"sbbw %ax,%dx", "SBB DX,AX", DATA(G(0)|G(2),G(2),0,CF,ALL,0,0)},
        {"andq $-16,%rax", "AND RAX,-16", DATA(G(0),G(0),0,0,ALL,0,0)},
        {"subq %rsi,%rdi", "SUB RDI,RSI", DATA(G(6)|G(7),G(7),0,0,ALL,0,0)},
        {"xorl %eax,%eax", "XOR EAX,EAX", DATA(G(0),G(0),0,0,ALL,0,0)},
        {"cmpq %r11,%r10", "CMP R10,R11", DATA(G(11)|G(10),0,0,0,ALL,0,0)},
        {"testl $3,%eax", "TEST EAX,3", DATA(G(0),0,0,0,ALL,0,0)},
        {"jmp named_target", "JMP named_target", {.flow=ASSEMBLAIR_FLOW_DIRECT_JUMP}},
        {"je named_target", "JZ named_target", {.flags_read=ZF,.flow=ASSEMBLAIR_FLOW_COND_JUMP}},
        {"jnz named_target", "JNE named_target", {.flags_read=ZF,.flow=ASSEMBLAIR_FLOW_COND_JUMP}},
        {"call named_target@PLT", "CALL named_target", OPAQUE(ASSEMBLAIR_FLOW_DIRECT_CALL,G(4),false)},
        {"retq", "RET", OPAQUE(ASSEMBLAIR_FLOW_RETURN,G(4),false)},
        {"nop", "NOP", {.flow=ASSEMBLAIR_FLOW_NEXT}},
    };
    for(unsigned j=0;j<sizeof table/sizeof *table;j++){
        const Case *c=&table[j];
        AssemblairEffects att,holyc;
        if(!summarize(ASSEMBLAIR_ATT,c->att,&att)||!equal(att,c->expected)||
           (c->holyc&&(!summarize(ASSEMBLAIR_HOLYC_X64,c->holyc,&holyc)||!equal(holyc,c->expected)))){
            fprintf(stderr,"unexpected effect summary: %s | %s\n",c->att,c->holyc?c->holyc:"(no HolyC spelling)");
            return 1;
        }
    }
    return 0;
}

/* Reference mask intersections verify the dependencies a future consumer
 * would see, without implementing a motion or memory-alias policy here. */
static int dependency_check(void){
    AssemblairEffects full,partial,use,unrelated,store,new_base,cmp,adc,branch,lea;
    CHECK(summarize(ASSEMBLAIR_ATT,"movl $1,%eax",&full));
    CHECK(summarize(ASSEMBLAIR_ATT,"movb $2,%al",&partial));
    CHECK(summarize(ASSEMBLAIR_ATT,"movq %rax,%rcx",&use));
    CHECK(summarize(ASSEMBLAIR_ATT,"movq %r8,%r9",&unrelated));
    CHECK(summarize(ASSEMBLAIR_ATT,"movq %r11,8(%r9,%r12,2)",&store));
    CHECK(summarize(ASSEMBLAIR_ATT,"movq %rax,%r12",&new_base));
    CHECK(summarize(ASSEMBLAIR_ATT,"cmpq $3,%rax",&cmp));
    CHECK(summarize(ASSEMBLAIR_ATT,"adcq $1,%r11",&adc));
    CHECK(summarize(ASSEMBLAIR_ATT,"jz finished",&branch));
    CHECK(summarize(ASSEMBLAIR_ATT,"leaq 8(%r9,%r12,2),%r11",&lea));
    CHECK((full.gpr_write&partial.gpr_read)==G(0)); /* RAW through preserved upper bits */
    CHECK((full.gpr_write&partial.gpr_write)==G(0)); /* WAW, even across sizes */
    CHECK((use.gpr_read&full.gpr_write)==G(0)); /* WAR across width aliases */
    CHECK((partial.gpr_write&use.gpr_read)==G(0));
    CHECK(!(unrelated.gpr_write&(full.gpr_read|full.gpr_write)));
    CHECK(!full.gpr_read&&(partial.gpr_read&partial.gpr_write)==G(0));
    CHECK((new_base.gpr_write&store.address_gpr_read)==G(12));
    CHECK((new_base.gpr_write&lea.address_gpr_read)==G(12)&&!lea.memory_read&&!lea.memory_write);
    CHECK((cmp.flags_write&adc.flags_read)==CF&&(cmp.flags_write&branch.flags_read)==ZF);
    CHECK((adc.flags_write&branch.flags_read)==ZF);
    return 0;
}

static int rejects_and_fallback(void){
    const AssemblairEffects wanted=OPAQUE(ASSEMBLAIR_FLOW_UNKNOWN,0,true);
    AssemblairEffects e=assemblair_legacy_effects();
    CHECK(equal(e,wanted));
    unsigned char before[sizeof e];memcpy(before,&e,sizeof e);

    AssemblairInsn i;
    CHECK(assemblair_parse(ASSEMBLAIR_ATT,"movq $0x80000000,(%rax)",&i)==ASSEMBLAIR_OK);
    CHECK(!assemblair_effects(&i,&e)); /* shape-valid but unencodable immediate */
    CHECK(!assemblair_effects(NULL,&e)&&!assemblair_effects(&i,NULL));
    i.opcode=(AssemblairOpcode)1000;
    CHECK(!assemblair_effects(&i,&e));
    CHECK(assemblair_parse(ASSEMBLAIR_ATT,"leaq (%rax,%r12,8),%rax",&i)==ASSEMBLAIR_OK);
    i.arg[1].memory.index=4; /* malformed RSP index must not become an effect */
    CHECK(!assemblair_effects(&i,&e));
    CHECK(!memcmp(&e,before,sizeof e));
    CHECK(assemblair_parse(ASSEMBLAIR_ATT,"mfence",&i)==ASSEMBLAIR_UNSUPPORTED);
    CHECK(equal(assemblair_legacy_effects(),wanted)); /* no inferred fence */
    return 0;
}

int main(void){
    CHECK(cases()==0);
    CHECK(dependency_check()==0);
    CHECK(rejects_and_fallback()==0);
    puts("Assemblair typed effects: AT&T/HolyC aliases, memory/address, flags, flow and fallback passed");
    return 0;
}
