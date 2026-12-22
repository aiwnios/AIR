#if !__has_builtin(__builtin_alloca)
#error unavailable
#endif
_Static_assert(sizeof(__builtin_alloca(4))==sizeof(void *),"unevaluated builtin");
void *alloca(unsigned long);
extern int inspect(char *,int,int,int,int,int,int,int);
static int side;
static int count(int n){++side;return n;}
int gate(int n) {
  char *base=alloca(count(n));
  if(((unsigned long)base&15)!=0)return 9;
  for(int j=0;j<n;j++)base[j]=9;
  char *kept;
  {
    volatile char vla[n];
    vla[1]=7;
    kept=__builtin_alloca(count(n+3));
    for(int j=0;j<n+3;j++)kept[j]=17;
    if(vla[1]!=7)return 1;
  }
  for(int k=0;k<32;k++){
    volatile char next[n];
    for(int j=0;j<n;j++)next[j]=29;
    if(next[n-1]!=29||kept[n-1]!=17)return 2;
  }
  return side!=2||kept[n]!=17||base[n-1]!=9||
    inspect(kept,1,2,3,4,5,6,n)!=17+21+n;
}
