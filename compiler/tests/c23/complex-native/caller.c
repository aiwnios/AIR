#include "common.h"
#include <stdint.h>
#include <string.h>

static int bits(cf *z,uint64_t expected) {
    uint64_t word;
    memcpy(&word,z,sizeof word);
    return word==expected;
}
int main(void) {
    cf (*volatile ind)(cf)=conjugate;
    cf a=ind(__builtin_complex(1.25f,0.0f));
    cf b=conjugate(__builtin_complex(__builtin_nansf("0x1234"),-2.0f));
    cf c=overflow(1,2,3,4,5,6,7,8,__builtin_complex(3.0f,-9.0f),4);
    cf d=__builtin_complex(1.25f,__builtin_nansf("1"));
    if (!bits(&a,0x800000003fa00000ULL) ||
        !bits(&b,0x400000007f801234ULL) ||
        __real__ c!=39 || __imag__ c!=-5 ||
        bitint_alias(d)!=(_BitInt(33))0x13fa00000ULL)return 1;
    return 0;
}
