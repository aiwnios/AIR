typedef typeof(nullptr) null_t;
static int marker;
static null_t returns_null(void) { ++marker; return nullptr; }
static int argument(null_t n) { return !n; }
#ifdef INVALID
void rejected(void) {
  int i = nullptr;
  float f = nullptr;
  null_t n = 1;
  n = 1.0;
  (void)(null_t)(int)(float)0.0;
  (void)(int)n;
  (void)(n > (int *)0);
  (void)(n != 7);
  (void)+n;
  (void)(i ? n : 0);
  (void)argument(1);
  (void)f;
}
#else
int main(void) {
  null_t n = 0;
  void *p = (void *)returns_null();
  bool b = n;
  return marker != 1 || p != nullptr || b || (bool)n ||
         !argument((null_t)0) || !argument(nullptr) || n != 0 ||
         (1 ? p : nullptr) != p || (1 ? n : nullptr) != nullptr;
}
#endif
