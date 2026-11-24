#pragma once
#include "../../../format_internal.h"
#include "../../../wide_encode.h"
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
