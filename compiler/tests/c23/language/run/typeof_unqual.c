int main(void) {
    volatile const int source = 17;
    typeof_unqual(source) n = source;
    typeof(n) *p = &n;
    *p += 2;
    return n != 19;
}
