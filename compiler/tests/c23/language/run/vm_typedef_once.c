static int n=2;
int main(void) {
    typedef int Row[++n];
    if (n!=3) return 1;
    Row a, b;
    if (sizeof a!=12 || sizeof b!=12 || sizeof(Row)!=12 || n!=3) return 2;
    n=15;
    Row c;
    if (sizeof c!=12) return 3;
    c[2]=9;
    return c[2]!=9;
}
