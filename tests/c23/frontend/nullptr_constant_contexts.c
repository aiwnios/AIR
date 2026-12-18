/* nullptr is a value, not an integer constant. Each context must reject
   it independently, without stopping before the remaining declarations. */
struct record { int member; int : nullptr; };
enum enumerated { item = nullptr };
alignas(nullptr) int aligned;
int array[2] = { [nullptr] = 1 };
static_assert(nullptr, "not integer");
void dispatch(int n) {
  switch (n) { case nullptr: break; default: break; }
  switch (n) { case 1 ... nullptr: break; default: break; }
  switch (n) { case nullptr ... 1: break; default: break; }
  switch (nullptr) { case 0: break; default: break; }
}
