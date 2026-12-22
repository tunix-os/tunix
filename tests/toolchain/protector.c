// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/wait.h>
#include <unistd.h>

extern uintptr_t __stack_chk_guard;

__attribute__((noinline)) static void change_guard(void) {
    volatile char local[32];
    local[0] = 1;
    __asm__ volatile("" : : "r"(local) : "memory");
    __stack_chk_guard ^= 0x100;
}

int main(void) {
    uintptr_t expected;
    const void* random = (const void*)getauxval(AT_RANDOM);
    if (!random)
        return 1;
    memcpy(&expected, random, sizeof(expected));
    if ((expected & ~(uintptr_t)255) != __stack_chk_guard)
        return 2;
    pid_t pid = fork();
    if (!pid) {
        change_guard();
        _exit(2);
    }
    int status;
    if (pid < 0 || waitpid(pid, &status, 0) != pid || !WIFEXITED(status) ||
        WEXITSTATUS(status) != 127)
        return 3;
    puts("GNU stack protector passed");
    return 0;
}
