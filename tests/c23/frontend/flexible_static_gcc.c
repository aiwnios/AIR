/* GCC also accepts brace elision / a designator through the flexible tail. */
struct flex { int header; char tail[]; };
struct flex indexed = { .tail = { [3] = 'X' }, .tail[5] = 'Y' };
struct flex text_patch = { .tail = "ABC", .tail[4] = 'z' };
struct flex elided = { 8, 3, 4, 5 };
static struct flex empty_keys = { 3, { -1, -1, -1, -1, -1, -1, -1, -1 } };
_Static_assert(sizeof empty_keys == sizeof(struct flex), "nominal flexible-array size");

int main(void) {
    static struct flex local = { 2, { -1, 4 } };
    return empty_keys.header != 3 || empty_keys.tail[7] != -1 ||
           local.header != 2 || local.tail[1] != 4 || indexed.tail[0] || indexed.tail[3] != 'X' ||
           indexed.tail[4] || indexed.tail[5] != 'Y' ||
           text_patch.tail[0] != 'A' || text_patch.tail[2] != 'C' ||
           text_patch.tail[3] || text_patch.tail[4] != 'z' ||
           elided.header != 8 || elided.tail[0] != 3 || elided.tail[2] != 5;
}
