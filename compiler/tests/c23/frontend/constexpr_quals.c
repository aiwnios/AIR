constexpr void *p = 0;
extern typeof(p) *pp;
extern void *const *pp;
constexpr const int *q = nullptr;
extern typeof(q) *qp;
extern const int *const *qp;
constexpr int *matrix[2][2] = {{nullptr,nullptr},{nullptr,nullptr}};
extern typeof(matrix) *mp;
extern int *const (*mp)[2][2];
constexpr auto inferred = (volatile int *)0;
extern typeof(inferred) *ip;
extern volatile int *const *ip;
constexpr unsigned char a[] = {7, 9};
extern typeof(a) *ap;
extern const unsigned char (*ap)[2];
int main(void) {
  return p != nullptr || q != nullptr || matrix[1][1] != nullptr || a[1] != 9;
}
