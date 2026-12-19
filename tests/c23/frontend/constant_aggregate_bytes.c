union Word { unsigned int word; unsigned char u[4]; signed char s[4]; char plain[4]; };
union Wider { unsigned short half; unsigned char u[4]; };
struct Fields { unsigned char tag; unsigned int payload; };
struct Nest { unsigned short lead; union Word words[2]; unsigned char tail; };

unsigned known_bytes(void) {
    const union Word w = {0xC84212F0u};
    return ((unsigned)w.u[0]) + ((unsigned)w.u[1] << 8) +
           ((unsigned)w.u[2] << 16) + ((unsigned)w.u[3] << 24);
}

int known_signed(void) {
    const union Word w = {0xC84212F0u};
    return (int)w.s[0] + 256 * (int)w.s[3];
}

int known_plain(void) {
    const union Word w = {0xC84212F0u};
    return w.plain[3];
}

unsigned known_nested(void) {
    const struct Nest table = {.words = {[1] = {.word = 0xC84212F0u}}};
    const unsigned char values[] = {7, 0x91};
    return (unsigned)table.words[1].u[(unsigned)(1 + 1)] +
           (unsigned)table.words[0].u[1] + (unsigned)table.tail + values[1];
}

unsigned raw_character_view(void) {
    const struct Fields x = {11, 0x44332211u};
    return ((const unsigned char *)&x)[__builtin_offsetof(struct Fields, payload) + 1];
}

unsigned known_active_designator(void) {
    const union Word w = {.u = {[2] = 77}};
    return w.u[2] + w.u[1];
}

static unsigned target_byte(void) {
    const union Word mask = {1};
    return mask.u[0];
}

unsigned direction(unsigned n) {
    return target_byte() ? n + 4 : n + 9;
}

static volatile unsigned observed;
__attribute__((noinline)) void escape(const void *p) {
    observed = ((const unsigned char *)p)[0];
}

unsigned escaped(void) {
    const union Word w = {0xC84212F0u};
    escape(&w);
    return w.u[0] + observed;
}

unsigned changed(unsigned x) {
    union Word w = {0xC84212F0u};
    w.word = x; /* overlapping write must remain visible through the byte view */
    return w.u[0];
}

unsigned qualified(void) {
    const volatile union Word w = {0xC84212F0u};
    return w.u[0];
}

unsigned volatile_view(void) {
    const union Word w = {0xC84212F0u};
    return ((const volatile unsigned char *)&w)[0];
}

unsigned atomic_leaf(void) {
    const struct { _Atomic unsigned char c; } a = {17};
    return a.c;
}

unsigned conditional(unsigned choose) {
    if (choose) {
        const union Word w = {0xC84212F0u};
        return w.u[0];
    }
    return 17;
}

unsigned dynamic_index(unsigned i) {
    const union Word w = {0xC84212F0u};
    return w.u[i];
}

unsigned opaque(void) {
    const union Word w = {0xC84212F0u};
    __asm__ volatile ("" : : "m"(w) : "memory");
    return w.u[0];
}

unsigned unknown_padding(void) {
    const struct Fields x = {11, 0x44332211u};
    return ((const unsigned char *)&x)[1]; /* No language-defined pad value. */
}

unsigned unknown_inactive_tail(void) {
    const union Wider x = {0x1432};
    return x.u[3]; /* Beyond the known representation of the active member. */
}

int main(void) {
    if (known_bytes() != 0xC84212F0u || known_signed() != -16 + 256 * -56) return 1;
    if (known_plain() != ((char)0xC8)) return 2;
    if (known_nested() != 0x42 + 0x91 || raw_character_view() != 0x22 ||
        known_active_designator() != 77 || direction(10) != 14) return 3;
    if (escaped() != 2 * 0xF0 || changed(0xE2B1u) != 0xB1 ||
        qualified() != 0xF0 || volatile_view() != 0xF0 || atomic_leaf() != 17) return 4;
    if (conditional(1) != 0xF0 || conditional(0) != 17 ||
        dynamic_index(3) != 0xC8 || opaque() != 0xF0) return 5;
    return 0;
}
