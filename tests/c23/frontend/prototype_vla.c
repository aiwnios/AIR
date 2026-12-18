int first(int n, int (*values)[*][5]);
int first(int n, int (*values)[n][5]) { return (*values)[0][0]; }

int fixed(int (*values)[*]);
int fixed(int (*values)[4]) { return (*values)[3]; }

static void use_callback(void (*callback)(int data[*]), int *data) {
  callback(data);
}
static void assign(int data[]) { data[3] = 18; }

int main(void) {
  int n = 2, *bound = &n;
  int values[*bound][5], scalar[4];
  values[0][0] = 42;
  use_callback(assign, scalar);
  return sizeof values != 10 * sizeof(int)
      || first(n, &values) != 42 || fixed(&scalar) != 18;
}
