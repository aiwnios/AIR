#include <sys/mman.h>
#include <unistd.h>
void conditional(unsigned char *,int);
void strided(unsigned char *,const unsigned char *,unsigned,int);
void bit(unsigned char *,int);
int main(void){
    long n=sysconf(_SC_PAGESIZE);
    unsigned char *base=mmap(0,n*2,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
    if(base==MAP_FAILED||mprotect(base+n,n,PROT_NONE))return 1;
    unsigned char *end=base+n-1;
    conditional(end+1,0);
    strided(end+1,end+1,16,0);
    bit(end,0);
    conditional(end,1);
    if(*end!=7)return 2;
    end[-1]=41;
    *end=6;
    bit(end-1,1);
    if(end[-1]!=41||*end!=7)return 3;
    unsigned char src[5]={1,2,3,4,5};
    for(unsigned j=0;j<10;j++)base[j]=99;
    strided(base,src,5,1);
    for(unsigned j=0;j<5;j++)if(base[2*j]!=src[j]||base[2*j+1]!=99)return 4;
    return 0;
}
