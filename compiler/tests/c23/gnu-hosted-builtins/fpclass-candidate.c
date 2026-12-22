#define C(x) __builtin_fpclassify(-191,241,-274,381,-87,(x))
_Static_assert(C(-0.0)==-87 && C(0x1p-1074)==381 && C(__builtin_nans("19"))==-191, "constant classification");
_Static_assert(C(__builtin_inff())==241 && C(0x1p-16494Q)==381 && C(0x1p-16382Q)==-274,"widths");
int classify_f(float x) {return C(x);}
int classify_d(double x) {return C(x);}
int classify_ld(long double x) {return C(x);}
int classify_q(__float128 x) {return C(x);}
int classify_h(_Float16 x) {return C(x);}
int once;int single(double x){return C((++once,x));}
