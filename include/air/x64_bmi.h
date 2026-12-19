/* Explicit x86 BMI/BMI2 instruction fields shared by native AIR producers. */
#pragma once

typedef enum {
  AIR_BMI_NONE, AIR_BMI_TZCNT, AIR_BMI_BEXTR, AIR_BMI_BZHI, AIR_BMI_PDEP, AIR_BMI_PEXT
} AirBmiOp;
static inline unsigned air_x64_bmi_width(unsigned mode) { return mode & 15u; }
static inline unsigned air_x64_bmi_operation(unsigned mode) { return mode >> 4; }
