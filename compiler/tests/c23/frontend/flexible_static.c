struct ints { int head; int tail[]; };
struct ints one = { .head = 1, .tail = { 10 } };
struct ints several = { .head = 2, .tail = { 20, 21, 22, 23 } };
struct ints padding = { .head = 3, .tail = { [3] = 33 } };
struct ints empty = { .head = 4, .tail = {} };
struct ints nominal = { .head = 5 };

struct with_padding { long long head; char sep; char text[]; };
struct with_padding short_text = { .head = 1, .sep = '/', .text = "A" };
struct with_padding long_text = { .head = 2, .sep = '/', .text = "ABCDEFGHIJKLMNOPQ" };

struct reloc_tail { int x; int *p[]; };
static int global = 100;
struct reloc_tail relocs = { .x = 6, .p = { &global, &several.head } };

static_assert(sizeof one == sizeof(int));
static_assert(sizeof several == sizeof one);
static_assert(sizeof empty == sizeof(struct ints));
static_assert(sizeof short_text == sizeof(struct with_padding));
static_assert(sizeof long_text == sizeof short_text);
static_assert(__builtin_offsetof(struct with_padding, text) < sizeof short_text);

int main(void) {
    static struct ints block = { .head = 7, .tail = { 70, 71 } };
    struct ints automatic = { .head = 8 };
    if (one.head != 1 || one.tail[0] != 10) return 1;
    if (several.head != 2 || several.tail[0] != 20 || several.tail[3] != 23) return 2;
    if (padding.tail[0] || padding.tail[2] || padding.tail[3] != 33) return 3;
    if (empty.head != 4 || nominal.head != 5 || block.tail[1] != 71 || automatic.head != 8) return 4;
    if (short_text.text[0] != 'A' || short_text.text[1]) return 5;
    if (long_text.text[0] != 'A' || long_text.text[16] != 'Q' || long_text.text[17]) return 6;
    if (*relocs.p[0] != 100 || *relocs.p[1] != 2) return 7;
    return 0;
}
