// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <tunix/checked_copy.h>
#include <tunix/clock_page.hpp>
#include <sys/auxv.h>
#include <sys/prctl.h>
#include <errno.h>
#include <stdarg.h>

namespace {
unsigned long values[32][2];
unsigned count;
}

extern "C" {
bool __tunix_secure;
void __tunix_checked_copy_startup(uintptr_t);
void __tunix_clock_startup(uintptr_t);

void __tunix_auxiliary_startup(const uintptr_t* input) {
    for (; count < 32 && input[0]; input += 2) {
        values[count][0] = input[0];
        values[count++][1] = input[1];
        if (input[0] == TU_AT_CHECKED_COPY_V1)
            __tunix_checked_copy_startup(input[1]);
        if (input[0] == tunix::clock::auxiliary)
            __tunix_clock_startup(input[1]);
        if (input[0] == AT_SECURE)
            __tunix_secure = input[1] != 0;
    }
}

unsigned long getauxval(unsigned long tag) {
    for (unsigned i = 0; i < count; ++i)
        if (values[i][0] == tag)
            return values[i][1];
    errno = ENOENT;
    return 0;
}

int prctl(int option, ...) {
    uintptr_t value = 0, flags = 0;
    if (option == PR_SET_NO_NEW_PRIVS || option == PR_SET_THP_DISABLE) {
        va_list args;
        va_start(args, option);
        value = va_arg(args, unsigned long);
        if (option == PR_SET_THP_DISABLE)
            flags = va_arg(args, unsigned long);
        va_end(args);
    } else if (option != PR_GET_NO_NEW_PRIVS && option != PR_GET_THP_DISABLE) {
        errno = EINVAL;
        return -1;
    }
    const auto result = tunix_syscall6(TU_PRCTL, option, value, flags, 0, 0, 0);
    if (result < 0) {
        errno = -result;
        return -1;
    }
    return int(result);
}
}
