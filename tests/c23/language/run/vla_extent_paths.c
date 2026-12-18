static unsigned times;
static int rows(int n, int a[++times][n]) {
    if (times != 1) return 0;
    return a[1][n-1];
}

int main(void) {
    int m=3,n=5;
    int a[m][n];
    a[1][4]=23;
    int (*p)[n]=a;
    n=2; /* Neither indexing nor sizeof may use the new n. */
    if (sizeof a!=15*sizeof(int) || sizeof *p!=5*sizeof(int)) return 1;
    if ((p+2)-p!=2 || (p++)[1][4]!=23 || (*p)[4]!=23) return 2;
    if (rows(5,a)!=23) return 3;
    if (sizeof(int[++n])!=3*sizeof(int) || n!=3) return 4;
    static int (*q)[++n];
    if (sizeof *q!=4*sizeof(int) || n!=4) return 5;
    return 0;
}
