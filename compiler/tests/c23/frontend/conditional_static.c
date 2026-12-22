static int hidden = 17;
static int *constant_true = &hidden ?: 0;
static int *constant_false = (int *)0 ?: &hidden;
static int *nullptr_false = nullptr ?: &hidden;
static int *float_true = 0.125 ? &hidden : 0;
static char *empty = "" ?: "wrong";
static char *nul = (char *)0 ?: "selected";
static double frac_true = -0.5 ?: 9.0;
static double frac_false = -0.0 ?: 7.0;
static_assert((0 ?: 42) == 42);
static_assert((4 ?: 42) == 4);
static_assert((int)(0.0 ?: 42.0) == 42);

int main(void) {
    return constant_true != &hidden || constant_false != &hidden ||
           nullptr_false != &hidden || float_true != &hidden ||
           empty[0] != 0 || nul[0] != 's' || frac_true != -0.5 || frac_false != 7.0;
}
