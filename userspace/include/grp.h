#pragma once
#include <tunix.h>
struct group {
    char* gr_name;
    char* gr_passwd;
    gid_t gr_gid;
    char** gr_mem;
};
#ifdef __cplusplus
extern "C" {
#endif
struct group* getgrgid(gid_t);
struct group* getgrnam(const char*);
void setgrent(void);
struct group* getgrent(void);
void endgrent(void);
#ifdef __cplusplus
}
#endif
