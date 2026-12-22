int target_fn(int), leading_fn(int), identifier_fn(int), legacy_fn(int), legacy_spec_fn(int);
extern int target_obj, leading_obj, identifier_obj, legacy_renamed;
extern int *legacy_ptr;
extern int target_array[2], identifier_array[2], legacy_array[2];

int main(void)
{
    if (target_fn(9) != 61 || leading_fn(9) != 61 || identifier_fn(9) != 61 ||
        legacy_fn(9) != 61 || legacy_spec_fn(9) != 61)
        return 1;
    if (leading_obj != 17 || identifier_obj != 17 || legacy_renamed != 17)
        return 2;
    if (*legacy_ptr != 17 || identifier_array[0] != 23 || legacy_array[1] != 29)
        return 3;
    return target_array[1] != 29 || target_obj != 17;
}
