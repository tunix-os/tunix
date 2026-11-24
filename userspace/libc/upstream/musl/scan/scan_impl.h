#pragma once
#include "../format/format_math.h"
#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stddef.h>

#define INFINITY __builtin_inff()
#define NAN __builtin_nanf("")
#define isnan(x) __builtin_isnan(x)
#define fabsl(x) __builtin_fabsl(x)
#define copysignl(x, y) __builtin_copysignl(x, y)
#define scalbn __tunix_format_scalbn
#define scalbnl __tunix_scan_scalbnl
#define fmodl __tunix_scan_fmodl
long double __tunix_scan_scalbnl(long double, int);
long double __tunix_scan_fmodl(long double, long double);

typedef struct {
    const unsigned char* text;
    size_t position, origin;
    int nul;
    size_t limit;
    int scanning, blocked;
    void* context;
    int (*get)(void*);
    void (*put_back)(void*, int);
    int last;
    int ascii, failed;

} ScanInput;

/* String conversion preserves musl's NUL pseudo-stream convention. scanf uses
 * EOF/field-width stops instead, which must not consume or unget an extra byte.
 * Neither mode dereferences beyond NUL, including malformed input. */
static inline int shgetc(ScanInput* input) {
    if (input->get) {
        if (input->blocked || (input->limit && input->position - input->origin >= input->limit)) {
            input->blocked = 1;
            return -1;
        }
        int c = input->get(input->context);
        if (c < 0) {
            input->blocked = 1;
            if (c < -1)
                input->failed = 1;
            return -1;
        }
        input->last = c;
        ++input->position;
        // Numeric grammar is ASCII. Keep the original scalar for pushback.
        return input->ascii && c > 127 ? 128 : c;
    }
    if (input->scanning) {
        if (input->blocked || (input->limit && input->position - input->origin >= input->limit) ||
            !input->text[input->position]) {
            input->blocked = 1;
            return -1;
        }
        return input->text[input->position++];
    }
    if (input->nul)
        return 0;
    const int c = input->text[input->position++];
    input->nul = !c;
    return c;
}

static inline void shunget(ScanInput* input) {
    if (input->scanning && input->blocked)
        return;
    if (input->position) {
        if (input->put_back)
            input->put_back(input->context, input->last);
        --input->position;
    }
    input->nul = 0;
}

static inline void shlim(ScanInput* input, int limit) {
    input->limit = limit;
    input->blocked = 0;
    input->origin = input->position;
}

static inline size_t shcnt(ScanInput* input) {
    return input->position - input->origin;
}

long double __tunix_floatscan(ScanInput*, int, int);
unsigned long long __tunix_intscan(ScanInput*, unsigned, int, unsigned long long);
