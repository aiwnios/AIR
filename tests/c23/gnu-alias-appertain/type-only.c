int target_fn(int x) { return x + 7; }
int target_obj = 41;
int *target_ptr = &target_obj;
int target_array[2] = {43, 47};

int [[gnu::alias("target_fn")]] not_result_alias(int);
int not_suffix_alias(int) [[gnu::alias("target_fn")]];
extern int * [[gnu::alias("target_ptr")]] not_pointer_alias;
extern int not_array_alias[2] [[gnu::alias("target_array")]];
extern int [[gnu::alias("target_obj")]] not_obj_alias,
    true_obj_alias [[gnu::alias("target_obj")]];
int [[gnu::alias("nonexistent_a"), gnu::alias("nonexistent_b")]]
    true_fn_alias [[gnu::alias("target_fn")]] (int);
int [[gnu::alias("target_fn")]] ordinary_fn(int x) { return x - 5; }
struct [[gnu::alias("target_obj")]] Record { int value; };
struct Record ordinary_obj;
_Static_assert(sizeof(int [[gnu::alias("target_obj")]]) == sizeof(int), "");
