/* Test-only driver for the production ELF assembler API. */
#include "../../../tools/assemblair/ias.h"
int main(int argc, char **argv) {
  if(argc!=3)return 2;
  FILE *in=fopen(argv[1],"rb");
  if(!in){perror(argv[1]);return 2;}
  FILE *out=fopen(argv[2],"wb");
  if(!out){perror(argv[2]);fclose(in);return 2;}
  char detail[512];
  int rc=air_ias_assemble(in,out,argv[1],0,detail,sizeof detail);
  fclose(in);
  if(fclose(out)&&!rc)return 2;
  if(rc){fprintf(stderr,"ias: %s\n",detail);return 1;}
  return 0;
}
