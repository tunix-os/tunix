// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

/* Independent exec image used by the parent's repeated-startup measurement. */
#include <dlfcn.h>
#include <stdlib.h>
#include <unistd.h>

int main(int argc, char** argv) {
    if (argc != 3)
        return 80;
    void* module = dlopen("/usr/lib/sdk-test/plugin.so", RTLD_NOW);
    int (*page)(unsigned) = module ? (int (*)(unsigned))dlsym(module, "plugin_page") : NULL;
    int (*bss)(int) = module ? (int (*)(int))dlsym(module, "plugin_bss") : NULL;
    if (!page || !bss || page(0) != 0x12 || page(255) != 0x34 || bss(-1) != 0 || bss(99) != 99)
        return 81;
    char byte = 'x';
    if (write(atoi(argv[1]), &byte, 1) != 1 || read(atoi(argv[2]), &byte, 1) != 1)
        return 82;
    return dlclose(module) ? 83 : 0;
}
