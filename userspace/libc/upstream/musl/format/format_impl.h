#pragma once
#include "../../../format_internal.h"
#include "format_math.h"
#include <errno.h>
#include <ctype.h>
#include <limits.h>
#include <string.h>
#include <stdint.h>

typedef struct tunix_format_sink FILE;
#define NL_ARGMAX 9
#define signbit(x) __builtin_signbit(x)
#define isfinite(x) __builtin_isfinite(x)
#define frexpl __tunix_format_frexpl
#define scalbn __tunix_format_scalbn

/* Initial C locale: reject characters outside its single-byte repertoire. */
static int wctomb(char* output, wchar_t value) {
    if ((unsigned)value > 127) {
        errno = EILSEQ;
        return -1;
    }
    *output = value;
    return 1;
}
