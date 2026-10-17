#pragma once
#include <stdint.h>
#include <float.h>

/* Native x86-64 SysV long double storage. No host libm or kernel FP use. */
_Static_assert(LDBL_MANT_DIG == 64 && LDBL_MAX_EXP == 16384, "x87 long double required");

union ldshape {
    long double f;

    struct {
        uint64_t mantissa;
        uint16_t se;
    } i;
};

long double __tunix_format_frexpl(long double, int*);
double __tunix_format_scalbn(double, int);
_Static_assert(FLT_EVAL_METHOD == 0, "native SSE floating evaluation required");
typedef double double_t;
