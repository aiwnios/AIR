#if __STDC_VERSION__ >= 202311L
#include <stddef.h>
static_assert(_Generic(true, bool: 1, default: 0));
static_assert(_Generic(false, bool: 1, default: 0));
static_assert(_Generic(nullptr, nullptr_t: 1, default: 0));

int main(void) {
  void *p = nullptr;
  return !true || false || p != nullptr;
}
#else
static int true = 17;
enum { false = 42 };

static int nullptr(int true) {
  int false = 5;
  ++true;
  false += true;
  return *&false;
}

static int identifiers(void) {
  return true != 17 || false != 42 || nullptr(2) != 8;
}

#if __STDC_VERSION__ >= 199901L
#include <stdbool.h>
static int macros(void) {
  bool flag = true;
  return !flag || false;
}
#endif

int main(void) {
#if __STDC_VERSION__ >= 199901L
  if (macros()) return 1;
#endif
  return identifiers();
}
#endif
