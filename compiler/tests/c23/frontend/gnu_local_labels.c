#define ADD_TIMES(n) do { \
    __label__ again, end; \
    unsigned left = (n); \
    if (!left) goto end; \
    again: ++total; \
    if (--left) goto again; \
    end:; \
} while (0)

static unsigned separate(void) {
    unsigned total = 0;
    ADD_TIMES(2);
    ADD_TIMES(0);
    ADD_TIMES(3);
    return total;
}

static unsigned nested(void) {
    unsigned total = 0;
    { /* Block-local label shadows the function label below. */
        __label__ done;
        goto done;
        ++total;
        {
            __label__ done;
            done: total += 17;
        }
        done: {
            unsigned next = 9;
            total += next;
        }
    }
    goto done;
    total += 1000;
    done: return total;
}

int main(void) {
    return separate() != 5 || nested() != 9;
}
