static volatile unsigned observed;
static void capture(int n) { observed=observed*33u+(unsigned)n; }
unsigned exact(void) {
    for(int i=1;i<12;++i) capture(i);
    for(int i=11;i>=1;--i) capture(i);
    return observed;
}
void fallback(int n) {
    for(int i=0;i<n;++i) capture(i);
    for(int i=1;i<8;i++){ capture(i); if(i==2) break; }
    for(int i=1;i<8;i++) { capture(i); ++i; }
}
int main(void) {
    unsigned expected=0;
    for(int i=1;i<12;i++) expected=expected*33u+(unsigned)i;
    for(int i=11;i>=1;i--) expected=expected*33u+(unsigned)i;
    if(exact()!=expected)return 1;
    fallback(2);
    expected=expected*33u;
    expected=expected*33u+1u;
    expected=expected*33u+1u;
    expected=expected*33u+2u;
    for(unsigned i=1;i<8;i+=2)expected=expected*33u+i;
    return observed!=expected;
}
