typedef int alias;
int bad(void) { return _Generic(0, int: 1, alias: 2); }
