extern int undefined_function(void);
static inline void unused(void){undefined_function();}
static volatile int touch;
static int effect(void){return ++touch;}
static int test(void){
    if(0)undefined_function();
    int x=0?undefined_function():23;
    int y=1?35:undefined_function();
    if(effect()&&0)unused();
    if(effect()&&0&&undefined_function())undefined_function();
    if(effect()||1||undefined_function()); else undefined_function();
    while(1){break;{undefined_function();}}
    for(int n=0;n<1;n++){continue;undefined_function();}
    goto alive;
    if(0){alive: y+=3;}
    if(1)return x+y+touch;
    undefined_function();
}
static int computed(void) {
    void *p=&&entered;
    goto *p;
    if(0){entered:return 8;}
    return 99;
}
static int switch_entry(int n){
    switch(n){
        if(0) { case 3: return 7; }
        default: return 9;
    }
}
int main(void){return test()!=64||computed()!=8||switch_entry(3)!=7||switch_entry(4)!=9;}
