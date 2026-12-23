/* Five independent register operands plus a %h reference cannot fit in the
 * four legacy a/b/c/d homes. GCC reports impossible constraints; AIR must
 * reject this instead of handing GAS an instruction with a REX prefix. */
int f(int a, int b, int c, int d, int e) {
    int A = 0, B = 0, C = 0, D = 0, E = 0;
    __asm__("movb %h0, %b1; movb %h2, %b3; movb %h4, %b5; movb %h6, %b7; movb %h8, %b9"
            : "+Q"(A), "+r"(B), "+Q"(C), "+r"(D), "+Q"(E),
              "+r"(a), "+Q"(b), "+r"(c), "+Q"(d), "+r"(e));
    return A + B + C + D + E;
}
