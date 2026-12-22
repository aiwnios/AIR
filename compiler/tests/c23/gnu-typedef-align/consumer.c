#include "fixture.h"
int main(void){
    struct Pair p=make(33,0x4433221188776655ULL);
    return p.tag!=33||read_pair(p)!=0x4433221188776676ULL;
}
