/* Direct typed API controls: bypass both dialect parsers on malformed inputs. */
#include "assemblair.h"
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define CHECK(expr) do { if(!(expr)){fprintf(stderr,"%s:%d: %s\n",__FILE__,__LINE__,#expr);return 1;} } while(0)

int main(void) {
    const AssemblairInsn base = {
        .opcode=ASSEMBLAIR_MOV,.width=8,.count=2,
        .arg={{.kind=ASSEMBLAIR_REGISTER,.gpr={11,8}},
              {.kind=ASSEMBLAIR_MEMORY,.memory={.base=0,.index=-1,.scale=1}}},
    };
    AssemblairInsn i=base;
    AssemblairCode out;
    CHECK(assemblair_encode(&i,&out)==ASSEMBLAIR_OK && out.size==3);
    i.arg[1].memory.disp_width=ASSEMBLAIR_DISP8;
    CHECK(assemblair_encode(&i,&out)==ASSEMBLAIR_OK && out.size==4);
    i.arg[1].memory.disp_width=ASSEMBLAIR_DISP32;
    CHECK(assemblair_encode(&i,&out)==ASSEMBLAIR_OK && out.size==7);
    unsigned char before[sizeof out];memcpy(before,&out,sizeof out);
    const AssemblairMemory invalid[]={
        {.base=-2,.index=-1,.scale=1},
        {.base=16,.index=-1,.scale=1},
        {.base=0,.index=-2,.scale=1},
        {.base=0,.index=16,.scale=1},
        {.base=0,.index=4,.scale=1},
        {.base=-1,.index=-1,.scale=1},
        {.base=0,.index=-1,.scale=0},
        {.base=0,.index=-1,.scale=8},
        {.base=0,.index=12,.scale=3},
        {.base=0,.index=-1,.scale=1,.displacement=INT64_C(2147483648)},
        {.base=0,.index=-1,.scale=1,.displacement=INT64_C(-2147483649)},
        {.base=0,.index=-1,.scale=1,.disp_width=(AssemblairDispWidth)7},
        {.base=0,.index=-1,.scale=1,.displacement=128,.disp_width=ASSEMBLAIR_DISP8},
        {.base=-1,.index=12,.scale=8,.disp_width=ASSEMBLAIR_DISP8},
        {.base=-1,.index=-1,.scale=1,.rip_relative=true,.disp_width=ASSEMBLAIR_DISP8},
        {.base=0,.index=-1,.scale=1,.rip_relative=true},
        {.base=-1,.index=12,.scale=1,.rip_relative=true},
        {.base=0,.index=-1,.scale=1,.rip_symbol="invalid_mode"},
        {.base=-1,.index=-1,.scale=1,.rip_relative=true,.rip_symbol="invalid@GOT"},
    };
    for(unsigned n=0;n<sizeof invalid/sizeof invalid[0];++n){
        i=base;i.arg[1].memory=invalid[n];
        CHECK(assemblair_encode(&i,&out)!=ASSEMBLAIR_OK);
        CHECK(!memcmp(before,&out,sizeof out));
    }
    i=base;memset(i.arg[1].memory.rip_symbol,'x',sizeof i.arg[1].memory.rip_symbol);
    i.arg[1].memory.base=-1;i.arg[1].memory.rip_relative=true;
    CHECK(assemblair_encode(&i,&out)!=ASSEMBLAIR_OK);
    CHECK(!memcmp(before,&out,sizeof out));
    i=base;i.arg[0]=i.arg[1];
    CHECK(assemblair_encode(&i,&out)!=ASSEMBLAIR_OK);
    CHECK(!memcmp(before,&out,sizeof out));
    i=base;
    unsigned char save[sizeof i];memcpy(save,&i,sizeof i);
    CHECK(assemblair_parse(ASSEMBLAIR_ATT,"{disp8} movq 128(%rax),%r11",&i)!=ASSEMBLAIR_OK);
    CHECK(!memcmp(save,&i,sizeof i));
    CHECK(assemblair_parse(ASSEMBLAIR_HOLYC_X64,"MOV R11,[RAX+3*RDX]",&i)!=ASSEMBLAIR_OK);
    CHECK(!memcmp(save,&i,sizeof i));
    return 0;
}
