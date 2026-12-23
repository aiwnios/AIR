/* Compile with -std=gnu11: Linux and other freestanding libraries define
   their own pre-C23 bool spelling as a typedef. */
typedef _Bool bool;
struct bools { bool first; bool second; };
_Static_assert(sizeof(struct bools)==2, "bool members");
int is_false(bool b) { return !b; }
