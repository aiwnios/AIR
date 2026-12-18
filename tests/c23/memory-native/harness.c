#define _DEFAULT_SOURCE
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

void *candidate_copy(void *,const void *,unsigned long);
void *candidate_move(void *,const void *,unsigned long);
void *candidate_set(void *,int,unsigned long);
int candidate_cmp(const void *,const void *,unsigned long);
void candidate_fixed(void *,const void *);
void *candidate_sequence(void *(*)(void),int (*)(void),unsigned long (*)(void));

unsigned long candidate_strlen(const char *);
unsigned long candidate_strlen_side(const char *(*)(void));
static int strlen_calls;
static const char *strlen_source(void){++strlen_calls;return "abc";}

static unsigned char sequenced[64];
static int first,second,third;
static void *dst(void){++first;return sequenced+3;}
static int value(void){++second;return -9;}
static unsigned long length(void){++third;return 21;}
static int sign(int n){return (n>0)-(n<0);}

int main(void){
    static unsigned char src[1024],a[1024],b[1024];
    unsigned long count=0;
    for(unsigned j=0;j<sizeof src;j++)src[j]=(unsigned char)((j*171+135)^(j>>3));
    for(unsigned n=0;n<300;n++){
        for(unsigned i=0;i<12;i++){
            int da=(int)i-6, sa=(int)((3*i)%11)-5;
            unsigned start=64+i;
            memcpy(a,src,sizeof a);memcpy(b,src,sizeof b);
            if(candidate_move(a+start+da,a+start+sa,n)!=a+start+da)return 1;
            memmove(b+start+da,b+start+sa,n);
            if(memcmp(a,b,sizeof a)!=0)return 2;
            if(candidate_copy(a+start,src+i,n)!=a+start)return 3;
            memcpy(b+start,src+i,n);
            if(memcmp(a,b,sizeof a)!=0)return 4;
            if(candidate_set(a+start,(int)(357*n+i),n)!=a+start)return 5;
            memset(b+start,(int)(357*n+i),n);
            if(memcmp(a,b,sizeof a)!=0)return 6;
            if(candidate_cmp(a,b,sizeof a)!=0)return 7;
            if(n){
                unsigned at=start + (i*79 + n/2)%n;
                a[at]^=177;
                if(sign(candidate_cmp(a+start,b+start,n))!=sign(memcmp(a+start,b+start,n)))return 8;
            }
            ++count;
        }
    }
    candidate_fixed(a+7,src+11);
    memcpy(b+7,src+11,35);memset(b+42,0x182,23);
    if(memcmp(a+7,b+7,58))return 9;
    if(candidate_sequence(dst,value,length)!=sequenced+3||first!=1||second!=1||third!=1)return 10;
    for(unsigned i=0;i<sizeof sequenced;i++)if(sequenced[i]!=(i>=3&&i<24?(unsigned char)-9:0))return 11;
    long page=sysconf(_SC_PAGESIZE);
    unsigned char *guard=mmap(NULL,4*page,PROT_NONE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
    if(guard==MAP_FAILED||mprotect(guard,page,PROT_READ|PROT_WRITE)||
       mprotect(guard+2*page,page,PROT_READ|PROT_WRITE))return 12;
    for(unsigned n=0;n<=129;n++){
        unsigned char *x=guard+page-n,*y=guard+3*page-n;
        candidate_set(x,55,n);candidate_set(y,0,n);
        candidate_copy(y,x,n);
        if(candidate_cmp(x,y,n))return 13;
    }
    for(unsigned n=0;n<130;n++){
        char *s=(char *)guard+page-1-n;
        memset(s,0xff,n);
        s[n]=0;
        if(candidate_strlen(s)!=n)return 14;
    }
    if(candidate_strlen_side(strlen_source)!=3||strlen_calls!=1)return 15;
    munmap(guard,4*page);
    printf("%lu cross-alignment cases, 130 guard-page length cases, builtins evaluated once\n",count);
    return 0;
}
