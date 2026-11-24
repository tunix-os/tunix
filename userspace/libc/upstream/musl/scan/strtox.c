/* Native public wrappers around the adapted musl floating scanner. */
#include "scan_impl.h"
#include "../../../scan_internal.h"
#include <stdlib.h>

long double __tunix_strtox(const char* text, char** end, int precision) {
    ScanInput input = {.text = (const unsigned char*)text};
    long double result = __tunix_floatscan(&input, precision, 1);
    if (end)
        *end = (char*)text + (input.position - input.origin);
    return result;
}
