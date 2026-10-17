#pragma once
#include <stddef.h>
#include <stdarg.h>

struct tunix_format_sink {
    void* context;
    int (*write)(void*, const char*, size_t);
    int error;
};
#ifdef __cplusplus
extern "C" {
#endif
int __tunix_format(struct tunix_format_sink*, const char*, va_list);
#ifdef __cplusplus
}
#endif
