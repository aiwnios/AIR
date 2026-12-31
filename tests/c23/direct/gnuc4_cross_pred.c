int p0(double a,double b){return __builtin_isgreater(a,b);}
int p1(double a,double b){return __builtin_isgreaterequal(a,b);}
int p2(double a,double b){return __builtin_isless(a,b);}
int p3(double a,double b){return __builtin_islessequal(a,b);}
int p4(double a,double b){return __builtin_islessgreater(a,b);}
int p5(double a,double b){return __builtin_isunordered(a,b);}
int sb(double a){return __builtin_signbit(a);}
