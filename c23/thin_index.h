#ifndef AIR_C23_THIN_INDEX_H
#define AIR_C23_THIN_INDEX_H
#include <stddef.h>

/* All participants must be explicit, prevailing objects of a non-interposable
 * executable link. This is not a linker symbol resolver for arbitrary inputs.
 * The caller owns scratch output paths. On error all outputs are unusable.
 * An empty import plan is a valid V1 summary; counts[] may be NULL. */
int air_thin_plan(size_t n,const char *const *summaries,const char *const *imports,
                  unsigned *counts,char *err,size_t errcap);
#endif
