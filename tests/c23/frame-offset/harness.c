#include <stdint.h>
#include <stdio.h>
extern uint64_t frame_probe(uint64_t,unsigned,unsigned);
extern uint64_t host_probe(uint64_t,unsigned,unsigned);
void mutate(unsigned short *p){*p=(unsigned short)(*p*3+9);}
int main(void){
  uint64_t x=UINT64_C(0x9e3779b97f4a7c15), check=0;
  for(unsigned i=0;i<16384;i++){
    x=x*UINT64_C(6364136223846793005)+1;
    unsigned n=(unsigned)(x>>16), esc=i&1;
    uint64_t air=frame_probe(x,n,esc), host=host_probe(x,n,esc);
    if(air!=host){
      fprintf(stderr,"i=%u AIR=%llu host=%llu\n",i,
              (unsigned long long)air,(unsigned long long)host);
      return 1;
    }
    check=check*257+host;
  }
  printf("16384 frame-offset cases: %016llx\n",(unsigned long long)check);
}
