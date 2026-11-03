#pragma once
#include <tunix.h>

#define CLONE_NEWNS TU_CLONE_NEWNS
#define CLONE_FS 0x200
#ifdef __cplusplus
extern "C" {
#endif
int unshare(int flags);
int setns(int descriptor, int type);
#ifdef __cplusplus
}
#endif
