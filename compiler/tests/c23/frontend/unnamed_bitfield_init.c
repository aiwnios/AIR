struct row {
    int a;
    char b;
    int x : 12, y : 4, : 0, : 4, z : 3;
    char c;
};
static struct row global = {1, 2, 3, 4, -3, 6};

union variant {
    unsigned : 3;
    int i;
    char b;
};
static union variant value = {11};

struct nested {
    unsigned : 1;
    struct {
        unsigned : 2;
        unsigned n : 4;
        unsigned : 0;
        int tail;
    };
    int last;
};
static struct nested from_designator = {.n = 9, 17, 23};

static int correct(const struct row *r) {
    return r->a==1 && r->b==2 && r->x==3 && r->y==4 && r->z==-3 && r->c==6;
}

int main(void) {
    volatile int seed = 3;
    struct row local = {1, 2, seed, 4, -3, 6};
    struct row selected = {.x=3, 4, -3, 6};
    union variant local_union = {seed};
    struct nested flat = {9, 17, 23};
    return !(correct(&global) && correct(&local) && selected.x==3 &&
             selected.y==4 && selected.z==-3 && selected.c==6 &&
             value.i==11 && local_union.i==3 &&
             flat.n==9 && flat.tail==17 && flat.last==23 &&
             from_designator.n==9 && from_designator.tail==17 &&
             from_designator.last==23);
}
