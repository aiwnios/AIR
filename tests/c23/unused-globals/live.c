/* Every object is reachable: enabling the prune must not perturb the object. */
static int live_array[4] = {1,2,3,4};
static const char live_text[] = "live";
int live_scalar = 9;

int live_read(void) { return live_array[0] + live_text[0] + live_scalar; }
int main(void) { return live_read() == 0; }
