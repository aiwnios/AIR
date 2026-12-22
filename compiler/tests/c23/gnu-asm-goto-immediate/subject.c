struct features { int prefix; unsigned char bits[16]; };
extern struct features feature_table;

static inline __attribute__((__always_inline__))
int lookup(unsigned short id, int route, int score)
{
    asm goto("testl %[route], %[route]\n"
             "jz 5f\n"
             "testb %[mask], %a[byte]\n"
             "jnz %l[yes]\n"
             "jmp %l[no]\n"
             "5:\n"
             ".pushsection .air_feature_ids, \"a\"\n"
             ".long %c[id]\n"
             ".popsection\n"
             : : [id] "i" (id), [route] "r" (route),
                 [mask] "i" (1 << (id & 7)),
                 [byte] "i" (&feature_table.bits[id >> 3])
             : "cc" : yes, no);
#if !IMPLICIT_FALLTHROUGH
    return score + 1000;
#endif
yes:
    return score + 10;
no:
    return score - 10;
}

#if REJECT
int unknown(unsigned short id, int route) { return lookup(id, route, 0); }
#else
int query(int *route, int *calls)
{
    int a = lookup(25, (*route)++, (*calls)++);
    int b = lookup(57, (*route)++, (*calls)++);
    int c = lookup(113, (*route)++, (*calls)++);
    return a * 10000 + b * 100 + c;
}
#endif
