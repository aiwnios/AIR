/* Each function is called from an independently compiled translation unit. */
extern long from_host(long);
extern long exported;
extern long optional(long) __attribute__((weak));

__attribute__((visibility("hidden"))) const long private_table[4] = {13, 19, 23, 31};
__attribute__((weak)) long choice(void) { return 7; }
long (*const callback)(long) = from_host;
long from_library(long index) {
    return callback(private_table[index & 3]) + exported + choice()
        + (optional ? optional(index) : 0);
}
