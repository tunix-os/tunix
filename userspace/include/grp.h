// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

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
/** Namespace-local public group metadata. These calls never grant credentials. */
int getgrgid_r(gid_t, struct group*, char*, size_t, struct group**);
int getgrnam_r(const char*, struct group*, char*, size_t, struct group**);
/** Include the primary group once; report the full required count on overflow. */
int getgrouplist(const char*, gid_t, gid_t*, int*);
/** Privileged credential change; rejects lists exceeding the kernel limit. */
int initgroups(const char*, gid_t);
void setgrent(void);
struct group* getgrent(void);
void endgrent(void);
#ifdef __cplusplus
}
#endif
