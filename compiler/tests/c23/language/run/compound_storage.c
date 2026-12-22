static int *counter(int x) {
    int *p = &(static int){9};
    *p += x;
    return p;
}
int main(void) {
    int *a = counter(2); int *b = counter(3);
    return a != b || *a != 14;
}
