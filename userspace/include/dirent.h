#pragma once
#include <tunix.h>

#ifdef __cplusplus
extern "C" {
#endif
/** Caller owns the vector and each copied entry; release each with free(). */
int scandir(const char*, struct dirent***, int (*)(const struct dirent*),
            int (*)(const struct dirent**, const struct dirent**));
int alphasort(const struct dirent**, const struct dirent**);
#ifdef __cplusplus
}
#endif
