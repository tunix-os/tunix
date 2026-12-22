// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#define RTLD_LAZY 1
#define RTLD_NOW 2
#define RTLD_NOLOAD 4
#define RTLD_LOCAL 0
#define RTLD_GLOBAL 0x100
#define RTLD_NODELETE 0x1000
#define RTLD_DEFAULT ((void*)0)
#define RTLD_NEXT ((void*)-1)
#define RTLD_DI_LMID 1
#define RTLD_DI_LINKMAP 2
#define RTLD_DI_TLS_MODID 9
#define RTLD_DI_TLS_DATA 10
#define RTLD_DI_PHDR 11
typedef long Lmid_t;
#define LM_ID_BASE 0

typedef struct {
    const char* dli_fname;
    void* dli_fbase;
    const char* dli_sname;
    void* dli_saddr;
} Dl_info;
#ifdef __cplusplus
extern "C" {
#endif
void* dlopen(const char*, int);
void* dlsym(void*, const char*);
/// Resolve exactly the requested symbol version, including non-default versions.
void* dlvsym(void*, const char*, const char*);
/// Return a borrowed name and address for the image owning an address.
int dladdr(const void*, Dl_info*);
/// Query a live handle. PHDR returns a header count, other successful queries return zero.
int dlinfo(void*, int, void*);
int dlclose(void*);
char* dlerror(void);
#ifdef __cplusplus
}
#endif
