struct padded { unsigned char tag; long payload; char tail; };
extern int all_zero(const void *,unsigned long);
extern int probe(int *);
int test(int n) {
    unsigned count=0;
    for(unsigned k=0;k<2;k++){
        unsigned char bytes[(++count,n)];
        if(!all_zero(bytes,sizeof bytes))return 1;
        bytes[1]=7;
    }
    if(count!=2)return 2;
    struct padded p;
    if(!all_zero(&p,sizeof p))return 3;
    unsigned char large[1025];
    if(!all_zero(large,sizeof large))return 4;
    volatile unsigned long sample;
    if(sample!=0)return 5;
    void *pointer;
    if(pointer!=0)return 6;
    int a, b=probe(&a);
    if(b!=17||a!=23)return 7;
    static int persistent=9;
    if(persistent!=9)return 8;
    return 0;
}
