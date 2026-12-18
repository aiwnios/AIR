extern double host_mix(int,float,double,long,float,double);
extern int host_varargs(unsigned,...);
float air_roundtrip(float a,float (*f)(float)) { return f(a); }
double air_mix(int a,float b,double c,long d,float e,double f) {
    return host_mix(a,b,c,d,e,f);
}
int air_varargs(void) {
    return host_varargs(9,0.25f,9,1.25f,8,2.25f,7,3.25f,6,4.25f,5,5.25f,4,
                           6.25f,3,7.25f,2,8.25f,1);
}
float air_stack(int a,float b,double c,int d,float e,double f,int g,float h,double i,
                int j,float k,double l,int m,float n,double o,int p,float q,int r) {
    return a+b+c+d+e+f+g+h+i+j+k+l+m+n+o+p+q+r;
}
float air_fmaf(float a,float b,float c) { return __builtin_fmaf(a,b,c); }
double air_fma(double a,double b,double c) { return __builtin_fma(a,b,c); }
double air_muladd(double a,double b,double c) { return a*b+c; }
float air_muladdf(float a,float b,float c) { return a*b+c; }
