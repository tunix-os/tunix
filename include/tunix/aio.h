// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <tunix/abi.h>

enum {
    TU_AIO_SUBMIT, TU_AIO_ERROR, TU_AIO_RETURN, TU_AIO_WAIT, TU_AIO_CANCEL, TU_AIO_WAIT_ALL,
};

enum {
    TU_AIO_READ, TU_AIO_WRITE, TU_AIO_SYNC, TU_AIO_DATASYNC,
};

enum {
    TU_AIO_CANCELED, TU_AIO_NOTCANCELED, TU_AIO_ALLDONE,
};

/* The control block's address is an image-local key. The kernel never
 * dereferences it. Descriptor rights and this request are captured at submit. */
struct tunix_aio_request {
    uint64_t key;
    uint64_t buffer;
    uint64_t length;
    int64_t offset;
    int32_t fd;
    uint32_t operation;
    struct tunix_sigevent completion;
};
