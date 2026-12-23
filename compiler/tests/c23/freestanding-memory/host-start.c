#include <stdio.h>
extern int run(unsigned long*);
int main(void){unsigned long digest=0;int x=run(&digest);if(x)return x;return fwrite(&digest,8,1,stdout)!=1;}
