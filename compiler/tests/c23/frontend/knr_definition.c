int through_proto(int, double);
int through_proto(a, b)
    signed char a;
    float b;
{
    return a * 100 + (int)(b * 8);
}

int later(a)
    unsigned char a;
{
    return a;
}
int later(int);

int no_prototype(a, c, b)
    double b;
    float c;
    short a;
{
    return a * 10 + (int)(b * 2) + (int)(c * 4);
}

int adjust_array_function(cb, a, n)
    register int n;
    int a[];
    int cb(int);
{
    return cb(a[n]);
}

#ifndef AIR_KNR_CALLEE_ONLY
static int double_it(int x) { return x * 2; }
int main(void) {
    int a[] = {4, 9};
    int (*unprototyped)() = no_prototype;
    if (through_proto(255, 0.75) != -94) return 1;
    if (later(260) != 4) return 2;
    if (no_prototype(65538, 1.75f, 4.5) != 36) return 3;
    if (unprototyped(1, 0.25f, 5.0) != 21) return 4;
    if (adjust_array_function(double_it, a, 1) != 18) return 5;
    return 0;
}
#endif
