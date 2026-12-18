#include "empty_abi.h"
volatile long seen;
int main(void){
 struct E e={};
 e=opaque(e,41,20);
 return seen!=61 || take_empty(1,2,3,4,5,6,e,7L,8.)!=36;
}
