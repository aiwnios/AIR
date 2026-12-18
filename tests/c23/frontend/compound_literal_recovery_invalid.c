/* Each declaration must be rejected independently, without lowering an
   invented constant or abandoning the rest of the translation unit. */
int input;
struct pair { int i; double d; };
void bad(int local) {
    (void)&(static int){9 / (input + 1)};
    (void)&(static thread_local struct pair){1, (double)input};
    (void)sizeof (static int *){&local};
    (void)&((register struct pair){0}.d);
    (void)sizeof(static int);
}
