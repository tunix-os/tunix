// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <elf.h>
#include <stddef.h>
#define ElfW(type) Elf64_##type

/** Public loader view. Fields borrow a mapped object and are read-only.
 * Keep its handle open across use. Use dl_iterate_phdr for a pinned traversal. */
struct link_map {
    Elf64_Addr l_addr;
    char* l_name;
    Elf64_Dyn* l_ld;
    struct link_map *l_next, *l_prev;
};

struct dl_phdr_info {
    Elf64_Addr dlpi_addr;
    const char* dlpi_name;
    const Elf64_Phdr* dlpi_phdr;
    Elf64_Half dlpi_phnum;
    unsigned long long dlpi_adds, dlpi_subs;
    size_t dlpi_tls_modid;
    void* dlpi_tls_data;
};

#ifdef __cplusplus
extern "C" {
#endif
/** Visit a stable load-order snapshot without the loader lock. Return the
 * first nonzero callback result, zero on completion or -1 on allocation failure. */
int dl_iterate_phdr(int (*)(struct dl_phdr_info*, size_t, void*), void*);
#ifdef __cplusplus
}
#endif
