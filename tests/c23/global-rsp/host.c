int stack_samples(unsigned int);
int stack_across_asm_call(unsigned int);
int second_tu_sampler(void);
int main(void) {
    for(unsigned n=2;n<511;n+=7){
        if(stack_samples(n))return 1;
        if(stack_across_asm_call(n))return 2;
        if(second_tu_sampler())return 3;
    }
    return 0;
}
