/* Compile with either -fsigned-char or -funsigned-char. */
#define CSEL(x) _Generic((x),char:1,signed char:2,unsigned char:3)
static_assert(CSEL((char)0)==1);
static_assert(CSEL((signed char)0)==2);
static_assert(CSEL((unsigned char)0)==3);
#ifdef __CHAR_UNSIGNED__
static_assert((char)-1>0);
#else
static_assert((char)-1<0);
#endif
