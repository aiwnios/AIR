int all_zero(const void *p,unsigned long n) {
    const unsigned char *b=p;
    for(unsigned long i=0;i<n;i++)if(b[i])return 0;
    return 1;
}
int probe(int *p) {
    if(*p!=0)return 19;
    *p=23;return 17;
}
int test(int);
int main(void){return test(13);}
