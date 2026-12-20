/* Distinct live source lines and a nested external call give line tables and
   the asynchronous unwind rows something observable to describe. */
extern int check_unwind(void);

__attribute__((noinline)) int gated_debug_leaf(int input) {
    volatile int value = input + 3;
    int seen = check_unwind();
    value *= 5;
    return value + seen;
}

__attribute__((noinline)) int gated_debug_outer(int input) {
    int value = gated_debug_leaf(input);
    return value + 11;
}
