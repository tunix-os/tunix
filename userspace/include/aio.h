// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <signal.h>
#include <sys/types.h>
#include <time.h>
#include <tunix/aio.h>

struct aiocb {
    int aio_fildes;
    off_t aio_offset;
    volatile void* aio_buf;
    size_t aio_nbytes;
    int aio_reqprio;
    struct sigevent aio_sigevent;
    int aio_lio_opcode;
};

#define AIO_CANCELED TU_AIO_CANCELED
#define AIO_NOTCANCELED TU_AIO_NOTCANCELED
#define AIO_ALLDONE TU_AIO_ALLDONE

#define LIO_READ 0
#define LIO_WRITE 1
#define LIO_NOP 2
#define LIO_WAIT 0
#define LIO_NOWAIT 1

#ifdef __cplusplus
extern "C" {
#endif
int aio_read(struct aiocb*);
int aio_write(struct aiocb*);
int aio_fsync(int, struct aiocb*);
int aio_error(const struct aiocb*);
ssize_t aio_return(struct aiocb*);
int aio_suspend(const struct aiocb* const[], int, const struct timespec*);
int aio_cancel(int, struct aiocb*);
int lio_listio(int, struct aiocb* const[], int, struct sigevent*);
#ifdef __cplusplus
}
#endif
