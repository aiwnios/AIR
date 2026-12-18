typedef int A[];
A a, b;
A a = {1};
A b = {2, 3};
A c = {[3] = 4};

typedef char C[];
C s1 = "one";
C s2 = "another";

static const int *file_literal = (A){1, 2, 3, 4, 5};
A d = {6, 7, 8, 9, 10, 11};

static_assert(sizeof a == sizeof(int));
static_assert(sizeof b == 2 * sizeof(int));
static_assert(sizeof c == 4 * sizeof(int));
static_assert(sizeof d == 6 * sizeof(int));
static_assert(sizeof s1 == 4 && sizeof s2 == 8);
static_assert(sizeof (A){0, 0} == 2 * sizeof(int));

int main(void) {
    A l1 = {3}, l2 = {4, 5};
    return b[1] != 3 || c[3] != 4 || s1[3] || s2[4] != 'h' ||
           file_literal[4] != 5 || l1[0] != 3 || l2[1] != 5 ||
           (A){5, 6, 7}[2] != 7;
}
