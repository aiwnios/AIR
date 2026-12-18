#include "register.h"
int second_tu_sampler(void) {
    unsigned long direct;
    asm volatile("movq %q1,%0" : "=r"(direct) : "r"(current_stack_pointer));
    return direct!=current_stack_pointer;
}
