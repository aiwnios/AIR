/* An omitted member and C23's empty scalar initializer both denote +0. */
struct value {
    int tag;
    float f;
    double d;
    long double ld;
};

static void init(int tag, struct value *dst) {
    *dst = (struct value){.tag = tag};
}

int main(void) {
    long double empty = {};
    struct value out;
    out.f = 2.0f;
    out.d = -4.0;
    out.ld = 1.0L;
    init(23, &out);
    return out.tag != 23 || out.f != 0.0f || out.d != 0.0 ||
           out.ld != 0.0L || empty != 0.0L;
}
