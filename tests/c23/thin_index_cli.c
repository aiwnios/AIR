/* Private fixture: expose the same planner called by the native driver. */
#include "../../tools/c23/thin_index.h"
#include "../../tools/c23/lto_protocol.h"
#include <stdio.h>
int main(int argc,char **argv) {
  const char *ins[AIR_C23_LTO_MAX_UNITS],*outs[AIR_C23_LTO_MAX_UNITS];
  unsigned counts[AIR_C23_LTO_MAX_UNITS];char msg[512];
  if(argc<3||argc%2==0||argc>1+2*AIR_C23_LTO_MAX_UNITS)return 2;
  size_t n=(size_t)(argc-1)/2;
  for(size_t i=0;i<n;++i){ins[i]=argv[1+2*i];outs[i]=argv[2+2*i];}
  if(air_thin_plan(n,ins,outs,counts,msg,sizeof msg)){fprintf(stderr,"%s\n",msg);return 1;}
  for(size_t i=0;i<n;++i)printf("%u\n",counts[i]);
  return 0;
}
