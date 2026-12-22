#include "vararg_aggregate.h"
int main(void){
 struct Pair p={13.,5};
 struct Memory m={8,12,24};
 W w=(W)21<<70;
 return consume_mix(0,p,m,w,33.)!=116 || consume_mix(1,1L,2L,3L,4L,5L,p,m,w,33.)!=131;
}
