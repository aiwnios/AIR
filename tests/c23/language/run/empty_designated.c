struct Row { int x[4]; int y; };
int main(void) {
    volatile int i = 3;
    struct Row zero = {};
    struct Row row = {.x[3] = 7, .y = 12};
    return row.x[i] + row.y != 19 || zero.x[i] || zero.y;
}
