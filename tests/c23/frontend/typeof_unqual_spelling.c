#ifdef __is_identifier
#if __is_identifier(__typeof_unqual) || __is_identifier(__typeof_unqual__)
#error underscored typeof_unqual spellings must be recognized as keywords
#endif
#if __STDC_VERSION__ < 202311L && !__is_identifier(typeof_unqual)
#error the unprefixed keyword must remain unavailable before C23
#endif
#endif

static const int source = 5;
typedef __typeof_unqual(source) Value;
static __typeof_unqual__(const int) other;

int main(void) {
    Value value = 20;
    other = value + 2;
    return other != 22;
}
