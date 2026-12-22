/* Per-ISA double-precision math/conversion entry points. */
#pragma once
#include <stddef.h>
#include <stdint.h>

double air_scalar_fabs(double x);
double air_scalar_sqrt(double x);
double air_scalar_floor(double x);
double air_scalar_ceil(double x);
double air_scalar_trunc(double x);
double air_scalar_round(double x);
double air_scalar_min(double a, double b);
double air_scalar_max(double a, double b);
int64_t air_scalar_f64_to_i64(double x);
uint64_t air_scalar_f64_to_u64(double x);
double air_scalar_i64_to_f64(int64_t x);
double air_scalar_u64_to_f64(uint64_t x);

double air_sse2_fabs(double x);
double air_sse2_sqrt(double x);
double air_sse2_floor(double x);
double air_sse2_ceil(double x);
double air_sse2_trunc(double x);
double air_sse2_round(double x);
double air_sse2_min(double a, double b);
double air_sse2_max(double a, double b);
int64_t air_sse2_f64_to_i64(double x);
uint64_t air_sse2_f64_to_u64(double x);
double air_sse2_i64_to_f64(int64_t x);
double air_sse2_u64_to_f64(uint64_t x);
int air_math_sse2_available(void);

double air_avx2_fabs(double x);
double air_avx2_sqrt(double x);
double air_avx2_floor(double x);
double air_avx2_ceil(double x);
double air_avx2_trunc(double x);
double air_avx2_round(double x);
double air_avx2_min(double a, double b);
double air_avx2_max(double a, double b);
int64_t air_avx2_f64_to_i64(double x);
uint64_t air_avx2_f64_to_u64(double x);
double air_avx2_i64_to_f64(int64_t x);
double air_avx2_u64_to_f64(uint64_t x);
int air_math_avx2_available(void);

double air_fabs(double x);
double air_sqrt(double x);
double air_floor(double x);
double air_ceil(double x);
double air_trunc(double x);
double air_round(double x);
double air_min(double a, double b);
double air_max(double a, double b);
int64_t air_f64_to_i64(double x);
uint64_t air_f64_to_u64(double x);
double air_i64_to_f64(int64_t x);
double air_u64_to_f64(uint64_t x);

/* Batched form: the vector payoff case. */
void air_sqrt_array(double *dst, const double *src, size_t n);
void air_sqrt_array_scalar(double *dst, const double *src, size_t n);
void air_sqrt_array_sse2(double *dst, const double *src, size_t n);
void air_sqrt_array_avx2(double *dst, const double *src, size_t n);
