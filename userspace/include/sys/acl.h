// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <tunix.h>
#ifdef __cplusplus
extern "C" {
#endif
/* POSIX.1e draft API. Text qualifiers are numeric UID/GID values. */
typedef struct __tunix_acl* acl_t;
typedef struct tunix_acl_entry* acl_entry_t;
typedef uint16_t* acl_permset_t;
typedef int acl_type_t;
typedef int acl_tag_t;
typedef int acl_perm_t;

enum {
    ACL_TYPE_ACCESS = 0x8000,
    ACL_TYPE_DEFAULT = 0x4000,
    ACL_FIRST_ENTRY = 0,
    ACL_NEXT_ENTRY = 1,
    ACL_USER_OBJ = 1,
    ACL_USER = 2,
    ACL_GROUP_OBJ = 4,
    ACL_GROUP = 8,
    ACL_MASK = 16,
    ACL_OTHER = 32,
    ACL_READ = 4,
    ACL_WRITE = 2,
    ACL_EXECUTE = 1
};

acl_t acl_init(int);
acl_t acl_dup(acl_t);
int acl_free(void*);
int acl_valid(acl_t);
int acl_create_entry(acl_t*, acl_entry_t*);
int acl_delete_entry(acl_t, acl_entry_t);
int acl_get_entry(acl_t, int, acl_entry_t*);
int acl_get_tag_type(acl_entry_t, acl_tag_t*);
int acl_set_tag_type(acl_entry_t, acl_tag_t);
void* acl_get_qualifier(acl_entry_t);
int acl_set_qualifier(acl_entry_t, const void*);
int acl_get_permset(acl_entry_t, acl_permset_t*);
int acl_set_permset(acl_entry_t, acl_permset_t);
int acl_clear_perms(acl_permset_t);
int acl_add_perm(acl_permset_t, acl_perm_t);
int acl_delete_perm(acl_permset_t, acl_perm_t);
int acl_get_perm(acl_permset_t, acl_perm_t);
int acl_calc_mask(acl_t*);
acl_t acl_get_file(const char*, acl_type_t);
acl_t acl_get_fd(int);
int acl_set_file(const char*, acl_type_t, acl_t);
int acl_set_fd(int, acl_t);
int acl_delete_def_file(const char*);
acl_t acl_from_text(const char*);
char* acl_to_text(acl_t, ssize_t*);
#ifdef __cplusplus
}
#endif
