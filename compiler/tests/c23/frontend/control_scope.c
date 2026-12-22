int main(void) {
    int x = 0;
    if (sizeof(enum { control = 1 }))
        x += sizeof(enum { left = control });
    else
        x += sizeof(enum { left = control });
    do
        x += sizeof(enum { body = 1 });
    while (x < sizeof(enum { body = 2 }));
    for (; x == 0; )
        x += sizeof(enum { iteration_only = 1 });
    enum { control = 2, left = 2, body = 2, iteration_only = 2 };
    return x != 2 * sizeof(int);
}
