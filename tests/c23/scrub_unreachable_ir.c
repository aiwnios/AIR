/* Compile directly too: cc -Ic23/frontend -Iinclude -fsanitize=address,undefined. */
#include <stdio.h>
#include <stdlib.h>
#include "cir.h"
#include "cir_scrub_unreachable.inc"
#define CHECK(c) do{if(!(c)){fprintf(stderr,"%s:%d: %s\n",__FILE__,__LINE__,#c);return 1;}}while(0)
#define BB(a) {a,sizeof(a)/sizeof(*a),sizeof(a)/sizeof(*a)}
int main(void){
 CirInst entry[]={{.op=CIR_CONST,.id=1},{.op=CIR_JUMP,.yes=2}};
 CirInst live[]={{.op=CIR_RETURN,.a=1}};
 CirInst orphan[]={{.op=CIR_CONST,.id=2},{.op=CIR_STORE,.a=1,.b=2},{.op=CIR_JUMP,.yes=2}};
 CirBlock cfg[]={BB(entry),BB(live),BB(orphan)};
 CirFn fn={.next_id=3,.len=3,.blocks=cfg};
 CirSwitchCase cases[]={{.target=3},{.target=3}};CirSwitch sw={.fallback=2,.count=2,.cases=cases};CirId arg=2;
 entry[1]=(CirInst){.op=CIR_SWITCH,.a=1,.dispatch=&sw};CHECK(!cir_scrub_unreachable(&fn));
 entry[1]=(CirInst){.op=CIR_BRANCH,.a=1,.yes=3,.no=2};CHECK(!cir_scrub_unreachable(&fn));
 entry[1]=(CirInst){.op=CIR_JUMP,.yes=2};
 fn.inline_homes=&arg;fn.ninline_homes=1;CHECK(!cir_scrub_unreachable(&fn));fn.ninline_homes=0;
 live[0].a=2;CHECK(!cir_scrub_unreachable(&fn));live[0].a=1;
 CirInst c0=entry[0];CirCall cc={.nargs=1,.args=&arg};
 entry[0]=(CirInst){.op=CIR_CALL,.id=1,.call=&cc};CHECK(!cir_scrub_unreachable(&fn));
 entry[0]=(CirInst){.op=CIR_OVERFLOW,.id=1,.call=&cc};CHECK(!cir_scrub_unreachable(&fn));
 entry[0]=(CirInst){.op=CIR_SELECT,.id=1,.yes=2};CHECK(!cir_scrub_unreachable(&fn));entry[0]=c0;
 unsigned blocked[]={CIR_LABEL_MARK,CIR_LABEL_ADDR,CIR_INDIRECT_JUMP,CIR_ASM,CIR_ATOMIC_OP,CIR_GNU_SETJMP};
 CirInst src=orphan[0];
 for(size_t i=0;i<sizeof blocked/sizeof *blocked;i++){orphan[0]=(CirInst){.op=blocked[i]};CHECK(!cir_scrub_unreachable(&fn));}
 orphan[0]=(CirInst){.op=CIR_CALL,.call_flags=CIR_CALL_RETURNS_TWICE};CHECK(!cir_scrub_unreachable(&fn));orphan[0]=src;
 fn.has_musttail=true;CHECK(!cir_scrub_unreachable(&fn));fn.has_musttail=false;
 entry[1].yes=9;CHECK(!cir_scrub_unreachable(&fn));entry[1].yes=2;
 CHECK(cir_scrub_unreachable(&fn)==1&&cfg[2].len==1&&orphan[0].op==CIR_UNREACHABLE);
 CHECK(entry[1].yes==2 && live[0].a==1 && fn.len==3 && !cir_scrub_unreachable(&fn));
 return 0;
}
