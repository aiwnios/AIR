static int accumulate(int value) {
    int total = value;
    int add(int k) { total += k; return total; }
    int repeat(int n) {
        if (!n) return total;
        add(1);
        return repeat(n - 1);
    }
    int child(int initial) {
        int near = initial;
        int deepest(int k) { near += k; total += near; return near; }
        return deepest(3);
    }
    int r1 = repeat(3);
    int r2 = child(2);
    int r3 = add(4);
    return r1 * 100 + r2 * 10 + r3;
}

static int parent(int seed) {
    int result = 0, same = 4;
    int a[2] = { 7, 9 };
    int wide(int p1, int p2, int p3, int p4, int p5, int p6, int p7) {
        same += p1 + p2 + p3 + p4 + p5 + p6 + p7 + seed;
        ++a[1];
        goto label;
        return -1;
    label:
        return same;
    }
    goto label;
    return -1;
label:
    result += wide(1, 2, 3, 4, 5, 6, 7);
    {
        int same = 20;
        int shadow(void) { return same + a[1]; }
        result += shadow();
    }
    return result + a[0];
}

int main(void) {
    return accumulate(7) != 1069 || accumulate(0) != 362 || parent(1) != 70;
}
