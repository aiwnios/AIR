/* Opt-in benchmark only. cJSON.c references this name instead of strtod;
 * every other translation unit, including this fallback, still uses libc. */
#include <float.h>
#include <stdlib.h>

double cjson_bench_integer_strtod(const char *s, char **end)
{
#if FLT_RADIX == 2 && DBL_MANT_DIG >= 53
    const unsigned char *p = (const unsigned char *)s;
    int negative = *p == '-';
    if (negative || *p == '+') ++p;
    if (*p >= '0' && *p <= '9') {
        long long magnitude = 0;
        do {
            /* The previous value was <= 2^53, so this multiplication is
             * safe even on the first digit that exceeds the exact range. */
            magnitude = magnitude * 10 + (*p++ - '0');
            if (magnitude > 9007199254740992LL) return strtod(s, end);
        } while (*p >= '0' && *p <= '9');
        if (*p == '\0') {
            double exact = (double)magnitude; /* exact under every rounding mode */
            if (end) *end = (char *)p;
            return negative ? -exact : exact; /* including negative zero */
        }
    }
#endif
    /* Delegate the entire original input, not a partially consumed suffix. */
    return strtod(s, end);
}
