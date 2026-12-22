// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#define CONCAT_IMPL(a, b) a##b
#define CONCAT(a, b) CONCAT_IMPL(a, b)

static __thread int value = DISK_TLS_ID;

__attribute__((constructor)) static void initialize() {
    ++value;
}

extern "C" int CONCAT(disk_tls_, DISK_TLS_ID)() {
    return value;
}
