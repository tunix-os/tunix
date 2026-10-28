#pragma once
#include <tunix.h>
#ifdef __cplusplus
extern "C" {
#endif
enum { PR_SET_NO_NEW_PRIVS = TU_PR_SET_NO_NEW_PRIVS, PR_GET_NO_NEW_PRIVS = TU_PR_GET_NO_NEW_PRIVS };

int prctl(int, ...);
#ifdef __cplusplus
}
#endif
