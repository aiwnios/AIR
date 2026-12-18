#include "bitabi.h"
int main(void){
   return !(a(-250)==-83 && b(60234)==19162 &&
            c(-0x32101010LL)==(-0x32101010LL)/3 &&
            d(0x7111222233334444ULL)==0x388891111999a222ULL);
}
