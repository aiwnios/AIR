/* Only private, direct, readonly _Bool parameters with unanimous inputs may
   select a branch. Keep visible/indirect calls, writes, and argument effects. */
extern int unavailable_bool_hook(void);
static int direct(_Bool x){ if(x)return unavailable_bool_hook(); return 41; }
static int chosen(_Bool x){ if(!x)return unavailable_bool_hook(); return 5; }
static int through_pointer(_Bool x){ return x ? 7 : 11; }
int (*volatile entry)(_Bool)=through_pointer;
static int mixed(_Bool x){ return x ? 3 : 2; }
static int changed(_Bool x){ x=!x; return x ? 13 : 17; }
static void toggle(_Bool *x){ *x=!*x; }
static int aliased(_Bool x){ toggle(&x); return x ? 19 : 23; }
static __attribute__((used)) int external_callee(_Bool x){ return x?31:37; }
__asm__(".globl external_alias\n.set external_alias,external_callee");
extern int external_alias(_Bool);
int side_effect;
int main(void){
    _Bool off=0,on=1;
    return direct(off)!=41||chosen(on)!=5||direct((++side_effect,0))!=41||side_effect!=1||
           entry(1)!=7||entry(0)!=11||mixed(1)!=3||mixed(0)!=2||
           changed(0)!=13||aliased(0)!=19||external_callee(0)!=37||external_alias(1)!=31;
}
