struct S { unsigned a; float b; };
const struct S *p=&(constexpr struct S){7,0.5};
int main(void) {
    return p->a != 7 || p->b != 0.5 || (constexpr float){(float)0x1.ffffffp0} != 2.0f;
}
