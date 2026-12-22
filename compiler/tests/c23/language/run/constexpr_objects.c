constexpr unsigned n = 6;
struct Pair { int x,y; };
constexpr struct Pair pair = {5, 13};
int main(void) {
    volatile unsigned index = 5;
    unsigned a[n] = {[n-1] = 4};
    return a[index] + pair.x + pair.y != 22;
}
