// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <aio.h>
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <stdlib.h>
#include <tunix.h>

extern "C" int __tunix_callback_register(const sigevent&, bool, uint64_t&);
extern "C" void __tunix_callback_forget(uint64_t);
extern "C" long __tunix_cancel_begin(long);
extern "C" void __tunix_cancel_complete();

namespace {
long invoke(unsigned operation, uintptr_t a, uintptr_t b = 0, uintptr_t c = 0,
            long number = TU_AIO) {
    return tunix_syscall6(number, operation, a, b, c, 0, 0);
}

long checked(long result) {
    if (result < 0) {
        errno = int(-result);
        return -1;
    }
    return result;
}

int make_notice(const sigevent& event, tunix_sigevent& notice) {
    notice = {0, event.sigev_notify, 0};
    if (event.sigev_notify == SIGEV_THREAD)
        return __tunix_callback_register(event, true, notice.value);
    if (event.sigev_notify == SIGEV_SIGNAL) {
        notice.signo = event.sigev_signo;
        memcpy(&notice.value, &event.sigev_value, sizeof(notice.value));
    }
    return 0;
}

void forget(const tunix_sigevent& notice) {
    if (notice.notify == SIGEV_THREAD)
        __tunix_callback_forget(notice.value);
}

int make_request(const aiocb& cb, unsigned operation, tunix_aio_request& request) {
    if (cb.aio_reqprio)
        return EINVAL;
    const bool data = operation == TU_AIO_READ || operation == TU_AIO_WRITE;
    request = {
        reinterpret_cast<uintptr_t>(&cb),
        data ? reinterpret_cast<uintptr_t>(cb.aio_buf) : 0,
        data ? cb.aio_nbytes : 0,
        data ? cb.aio_offset : 0,
        cb.aio_fildes,
        operation,
        {},
    };
    return make_notice(cb.aio_sigevent, request.completion);
}

int submit(const aiocb* cb, unsigned operation) {
    if (!cb)
        return checked(-EINVAL);
    tunix_aio_request request{};
    if (const auto error = make_request(*cb, operation, request))
        return checked(-error);
    const auto result = invoke(TU_AIO_SUBMIT, reinterpret_cast<uintptr_t>(&request), 1);
    if (result < 0)
        forget(request.completion);
    return checked(result);
}

long wait(unsigned operation, uintptr_t list, int count, const timespec* timeout = nullptr) {
    const auto number = __tunix_cancel_begin(TU_AIO);
    const auto result =
        number < 0 ? number
                   : invoke(operation, list, count, reinterpret_cast<uintptr_t>(timeout), number);
    if (result == -ECANCELED)
        __tunix_cancel_complete();
    return result;
}
}

int aio_read(aiocb* cb) {
    return submit(cb, TU_AIO_READ);
}

int aio_write(aiocb* cb) {
    return submit(cb, TU_AIO_WRITE);
}

int aio_fsync(int operation, aiocb* cb) {
    if (operation != O_SYNC && operation != O_DSYNC)
        return checked(-EINVAL);
    return submit(cb, operation == O_SYNC ? TU_AIO_SYNC : TU_AIO_DATASYNC);
}

int aio_error(const aiocb* cb) {
    return checked(invoke(TU_AIO_ERROR, reinterpret_cast<uintptr_t>(cb)));
}

ssize_t aio_return(aiocb* cb) {
    return checked(invoke(TU_AIO_RETURN, reinterpret_cast<uintptr_t>(cb)));
}

int aio_suspend(const aiocb* const list[], int count, const timespec* timeout) {
    if (count < 0)
        return checked(-EINVAL);
    return checked(wait(TU_AIO_WAIT, reinterpret_cast<uintptr_t>(list), count, timeout));
}

int aio_cancel(int fd, aiocb* cb) {
    return checked(invoke(TU_AIO_CANCEL, fd, reinterpret_cast<uintptr_t>(cb)));
}

int lio_listio(int mode, aiocb* const list[], int count, sigevent* event) {
    if ((mode != LIO_NOWAIT && mode != LIO_WAIT) || count < 0 || (count && !list))
        return checked(-EINVAL);
    constexpr size_t bytes_per_entry = sizeof(tunix_aio_request) + sizeof(uintptr_t);
    auto* requests = static_cast<tunix_aio_request*>(malloc(size_t(count) * bytes_per_entry));
    if (count && !requests)
        return checked(-EAGAIN);

    auto* keys = count ? reinterpret_cast<uintptr_t*>(requests + count) : nullptr;
    tunix_sigevent completion{0, SIGEV_NONE, 0};
    long status = 0;
    int ready = 0;
    for (int i = 0; i < count; ++i) {
        auto* cb = list[i];
        if (!cb || cb->aio_lio_opcode == LIO_NOP)
            continue;
        const auto op = cb->aio_lio_opcode;
        if (op != LIO_READ && op != LIO_WRITE) {
            status = -EINVAL;
            break;
        }
        if (const auto error =
                make_request(*cb, op == LIO_READ ? TU_AIO_READ : TU_AIO_WRITE, requests[ready])) {
            status = -error;
            break;
        }
        keys[ready] = requests[ready].key;
        ++ready;
    }
    if (!status && mode == LIO_NOWAIT && event)
        status = -make_notice(*event, completion);
    if (!status)
        status =
            invoke(TU_AIO_SUBMIT, reinterpret_cast<uintptr_t>(requests), ready,
                   completion.notify != SIGEV_NONE ? reinterpret_cast<uintptr_t>(&completion) : 0);
    if (status < 0) {
        for (int i = 0; i < ready; ++i)
            forget(requests[i].completion);
        forget(completion);
    }

    pthread_cleanup_push(free, requests);
    if (!status && mode == LIO_WAIT)
        status = wait(TU_AIO_WAIT_ALL, reinterpret_cast<uintptr_t>(keys), ready);
    pthread_cleanup_pop(1);
    return checked(status);
}
