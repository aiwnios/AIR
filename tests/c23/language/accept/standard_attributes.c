#if !__has_c_attribute(maybe_unused) || !__has_c_attribute(nodiscard)
#error expected C23 standard attributes
#endif
[[deprecated("prefer fresh")]] extern int old(void);
[[maybe_unused]] static int unused;
