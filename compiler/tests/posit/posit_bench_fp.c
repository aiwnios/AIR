/* Out-of-line call-matched control. Compile separately and link without LTO. */
double fp_add(double a, double b) { return a + b; }
double fp_sub(double a, double b) { return a - b; }
double fp_mul(double a, double b) { return a * b; }
double fp_div(double a, double b) { return a / b; }
