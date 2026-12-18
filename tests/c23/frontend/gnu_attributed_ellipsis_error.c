int no_named(__attribute__(()) ...);
int nested(int (__attribute__((unused)) ...));
int definition(__attribute(()) ...) { return 0; }
int named(int value, __attribute__(()) __attribute__((unused)) ...);
int valid_after(...);
int sentinel[-1];
