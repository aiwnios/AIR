typedef struct Item Item;
struct Wrapper { const Item *inner; };
struct Item { int x; };
static const Item value = {7};
static int read_alias(const struct Wrapper *p) { return p->inner->x; }
int main(void) {
    struct Wrapper obj = {&value};
    static_assert(sizeof(Item) == sizeof(int));
    return read_alias(&obj) != 7;
}
