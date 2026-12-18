/* The low word alone is 7, but the full C23 array extent is >2**64. */
char too_large[(((unsigned _BitInt(100))1)<<80) | 7];
