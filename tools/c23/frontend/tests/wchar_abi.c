/* Compile twice: -std=c23, and -std=c23 -fshort-wchar. */
#include <stddef.h>
static_assert(sizeof(wchar_t)==sizeof(L'x'));
static_assert(_Generic(L'x', wchar_t: 1));
static_assert(_Generic(&L"abc"[1], wchar_t *: 1));
#ifdef __WCHAR_UNSIGNED__
static_assert(sizeof(wchar_t)==2 && sizeof(L"\U0001f600")==6);
#else
static_assert(sizeof(wchar_t)==4 && sizeof(L"\U0001f600")==8);
#endif
