int target_fn(int x) { return x * 7 - 2; }
int target_obj = 17;
int *target_ptr = &target_obj;
int target_array[2] = {23, 29};

[[gnu::alias("target_fn")]] int leading_fn(int);
int identifier_fn [[gnu::__alias__("target_fn")]] (int);
int legacy_fn(int) __attribute__((alias("target_fn"), weak));
int __attribute__((alias("target_fn"))) legacy_spec_fn(int);
[[gnu::alias("target_obj")]] extern int leading_obj;
extern int identifier_obj [[gnu::alias("target_obj")]];
extern int * __attribute__((alias("target_ptr"))) legacy_ptr;
extern int identifier_array [[gnu::alias("target_array")]][2];
extern int legacy_array[2] __attribute__((alias("target_array")));
extern int with_asm_name __asm__("legacy_renamed") __attribute__((alias("target_obj")));
