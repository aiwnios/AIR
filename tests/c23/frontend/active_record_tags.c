/* A tag currently being defined may not compare compatible with a same
 * named outer type before its members are known. A repeat definition of
 * the same already-complete tag remains compatible by identity. */
struct shadow { char x[10]; } outer;
struct pending *outer_pending;
struct stable { char x[10]; } stable;
struct stable {
    char x[_Generic(&stable, struct stable *: 10, default: 1)];
};
union sample { char x[5]; } outer_union;

int main(void) {
    struct shadow {
        char x[_Generic(&outer, struct shadow *: 1, default: 10)];
    } inner;
    struct pending {
        char x[_Generic(outer_pending, struct pending *: 1, default: 10)];
    } inner_pending;
    union sample {
        char x[_Generic(&outer_union, union sample *: 1, default: 5)];
    } inner_union;
    static_assert(sizeof inner.x == 10);
    static_assert(sizeof inner_pending.x == 10);
    static_assert(sizeof inner_union.x == 5);
    /* Once complete, structurally matching distinct tags compare equal. */
    static_assert(_Generic(&outer, struct shadow *: 1, default: 0));
    static_assert(_Generic(&outer_union, union sample *: 1, default: 0));
    return 0;
}
