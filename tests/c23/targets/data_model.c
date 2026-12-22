/* The compiler's type model must agree with the target predefines. */
_Static_assert(sizeof(void *) == __SIZEOF_POINTER__, "pointer type vs predefine");
_Static_assert(sizeof(long) == __SIZEOF_LONG__, "long type vs predefine");
_Static_assert(sizeof(__SIZE_TYPE__) == __SIZEOF_POINTER__, "size_t vs pointer");
_Static_assert(sizeof(char) == 1, "byte");
int main(void) { return 0; }
