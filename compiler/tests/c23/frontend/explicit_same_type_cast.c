typedef unsigned int U;
typedef const int Qualified;
static Qualified data = 1;
extern int x;
extern typeof((Qualified)data) x;
int x = 7;

struct Bits { U a : 2; };

int main(void) {
    struct Bits b = {1};
    return ((U)b.a - 3) < 0 || sizeof((U)b.a) != sizeof(U) || x != 7;
}
