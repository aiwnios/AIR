int main(void) {
    typeof(nullptr) z = nullptr;
    int (*fn)(int) = z;
    int *p = z;
    return fn != nullptr || p != nullptr || !_Generic(z, typeof(nullptr): 1, default: 0);
}
