struct Existing { int member; };
struct Forward;
enum ExistingEnum { EXISTING = 1 };
int shared = 2;

int add_one(int i) { return i + 1; }

int main(void) {
  int sum = 0;
#ifndef ONLY_VALID_FOR_INIT
  for (int i = 0, add_one(int); i < 3; ++i) sum += add_one(i);
  for (static int i = 0; i < 3; ++i) sum += i;
  for (extern int shared; sum < 11;) sum += shared;
  for (enum { FIRST = 2 } i = FIRST; i < 3; ++i) sum += i;
  for (enum Introduced { SECOND = 3 } i = SECOND; i < 4; ++i) sum += i;
  for (typedef int LoopInt; sum < 21;) { LoopInt delta = 4; sum += delta; }
  for (struct IntroducedRecord { int count; } x = {2}; x.count; --x.count) sum += x.count;
  for (union IntroducedUnion { int count; } x = {1}; x.count; --x.count) sum += x.count;
#endif
  for (register int i = 0; i < 2; ++i) sum += i;
  for (struct Existing *p = 0; p;) break;
  for (struct Forward *p = 0; p;) break;
  for (enum ExistingEnum i = EXISTING; i; i = 0) sum += i;
  for (struct { int count; } x = {1}; x.count; --x.count) sum += x.count;
#ifndef ONLY_VALID_FOR_INIT
  return sum != 31;
#else
  return sum != 3;
#endif
}
