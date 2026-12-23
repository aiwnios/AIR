#ifndef AIR_C23_LTO_PROTOCOL_H
#define AIR_C23_LTO_PROTOCOL_H

/* Byte strings include a terminating zero on disk. V2 appends a sorted,
 * zero-terminated list of candidate call names after the definitions. */
#define AIR_C23_LTO_MAGIC "AIRCC-LTO-X64-SYSV\1"
#define AIR_C23_THIN_MAGIC "AIRCC-LTO-X64-SYSV\2"
enum { AIR_C23_LTO_MAX_UNITS = 32, AIR_C23_LTO_NAME = 127,
       AIR_C23_LTO_DEFS = 4096, AIR_C23_LTO_RECIPES = 256,
       AIR_C23_LTO_STEPS = 32, AIR_C23_LTO_FILE = 1024*1024,
       AIR_C23_THIN_REFS = 4096 };

#endif
