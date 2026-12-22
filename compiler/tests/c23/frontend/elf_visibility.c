#if !__has_attribute(visibility)
#error ELF visibility was not advertised
#endif

#if ROLE == 1
extern int hidden_data[2] __attribute__((visibility("hidden")));
extern int internal_data [[gnu::visibility("internal")]];
extern int protected_data __attribute__((visibility("protected")));
extern int default_data;
extern int missing_weak __attribute__((weak,visibility("hidden")));
extern int unused_hidden __attribute__((visibility("hidden")));

int * const ptr_initializer = hidden_data;
int probe(int expected_default) {
    return hidden_data[1] == 29 && internal_data == 53 &&
           protected_data == 67 && default_data == expected_default &&
           ptr_initializer[0] == 17 && &missing_weak == 0;
}
#elif ROLE == 2
int hidden_data[2] __attribute__((visibility("hidden"))) = {17,29};
int internal_data [[gnu::visibility("internal")]] = 53;
int protected_data __attribute__((visibility("protected"))) = 67;
int default_data = 73;
#elif ROLE == 3
int hidden_data[2] = {0,0};
int internal_data = 0;
int protected_data = 0;
int default_data = 107;
#else
extern int probe(int expected_default);
int main(int argc,char **argv) {
    (void)argv;
    return !probe(argc>1?107:73);
}
#endif
