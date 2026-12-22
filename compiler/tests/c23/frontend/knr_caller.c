int through_proto(int, double);
int later(int);
int no_prototype();
int adjust_array_function();
static int double_it(int x) { return x * 2; }
int main(void) {
    int a[] = {4, 9};
    if (through_proto(255, 0.75) != -94) return 1;
    if (later(260) != 4) return 2;
    if (no_prototype(65538, 1.75f, 4.5) != 36) return 3;
    if (adjust_array_function(double_it, a, 1) != 18) return 4;
    return 0;
}
