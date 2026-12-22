_BitInt(37) narrow(_BitInt(37));
unsigned _BitInt(125) transform(unsigned _BitInt(125),unsigned *);
int main(void){
    unsigned count=0;
    unsigned _BitInt(125) x=((unsigned _BitInt(125))1<<117)|0xffffffffffffffffULL;
    return transform(x,&count)!=x+3||count!=1||narrow(-0x123456789LL)!=(-0x123456789LL);
}
