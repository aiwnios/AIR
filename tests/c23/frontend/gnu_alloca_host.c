extern int gate(int);
int inspect(char *p,int a,int b,int c,int d,int e,int f,int n){
  return p[n-1]+a+b+c+d+e+f+n;
}
int main(void){return gate(127);}
