#pragma once
typedef float float_t;
typedef double double_t;

/* Floating classification is type-generic and evaluates each operand once.
 * These compiler operations require no host libm or runtime CPU dispatch. */
#define INFINITY (__builtin_inff())
#define NAN (__builtin_nanf(""))
#define HUGE_VAL (__builtin_huge_val())
#define HUGE_VALF (__builtin_huge_valf())
#define HUGE_VALL (__builtin_huge_vall())
#define FP_NAN 0
#define FP_INFINITE 1
#define FP_ZERO 2
#define FP_SUBNORMAL 3
#define FP_NORMAL 4
#define fpclassify(x) __builtin_fpclassify(FP_NAN, FP_INFINITE, FP_NORMAL, FP_SUBNORMAL, FP_ZERO, x)
#define isfinite(x) __builtin_isfinite(x)
#define isinf(x) __builtin_isinf_sign(x)
#define isnan(x) __builtin_isnan(x)
#define isnormal(x) __builtin_isnormal(x)
#define signbit(x) __builtin_signbit(x)
#define isgreater(x, y) __builtin_isgreater(x, y)
#define isgreaterequal(x, y) __builtin_isgreaterequal(x, y)
#define isless(x, y) __builtin_isless(x, y)
#define islessequal(x, y) __builtin_islessequal(x, y)
#define islessgreater(x, y) __builtin_islessgreater(x, y)
#define isunordered(x, y) __builtin_isunordered(x, y)

#ifdef __cplusplus
extern "C" {
#endif
/** Split into same-signed integral/fractional parts, preserving signed zero. */
double modf(double, double*);
double fmod(double, double);
double pow(double, double);
double fabs(double);
/** Double-precision elementary math; scalar x86/FMA paths, no kernel calls.
 * Floating exceptions/results follow the imported IEEE-754 algorithms; errno
 * reporting and complete float/long-double libm families are not promised. */
double acos(double);
double asin(double);
double atan(double);
double atan2(double, double);
double cos(double);
double cosh(double);
double sin(double);
double sinh(double);
double tan(double);
double tanh(double);
double exp(double);
double expm1(double);
double log(double);
double log10(double);
double log1p(double);
double ceil(double);
double floor(double);
double round(double);
double trunc(double);
double sqrt(double);
double scalbn(double, int);
double frexp(double, int*);
double ldexp(double, int);
double copysign(double, double);
#ifdef __cplusplus
}
#endif
