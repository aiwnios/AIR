#include <stdio.h>
int no_output(int);
int multi_output(int,int);
int fixed_output(int);
int tied_register(int,int);
int tied_memory(int);
int backed_edge(void);
int pinned_selector_fallback(int);
int shadowed_labels(int);
int reversed_numeric_labels(int);

int main(void) {
    for(int i=0;i<4096;i++){
        int mode=i%4, x=i-2048;
        unsigned long before,after;
        asm volatile("movq %%rbx,%0" : "=r"(before));
        int fixed=fixed_output(mode);
        asm volatile("movq %%rbx,%0" : "=r"(after));
        if(before!=after || fixed!=(mode?409:311)) return 1;
        if(no_output(mode)!=(mode?19:17)) return 2;
        if(multi_output(mode,x)!=x+(mode==1?111:mode==2?214:29)) return 3;
        if(tied_register(mode,x)!=x+(mode?600:505)) return 4;
        if(tied_memory(mode)!=(mode?2111:1111)) return 5;
        if(pinned_selector_fallback(mode)!=(mode?392:391)) return 6;
        if(shadowed_labels(mode)!=(mode?95:81)) return 8;
        if(reversed_numeric_labels(mode)!=(mode==1?43:mode==2?47:41)) return 9;
    }
    if(backed_edge()!=3847) return 7;
    puts("ASM GOTO PASS: 4096 calls per path family; control, memory, and ABI checks");
    return 0;
}
