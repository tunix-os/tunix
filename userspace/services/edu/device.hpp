// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <tunix.h>
#include <tunix/device.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <poll.h>
#include <stdio.h>

namespace edu {
inline tunix_device_request request(unsigned op) {
    tunix_device_request r{};
    r.version = TUNIX_DEVICE_VERSION;
    r.size = sizeof(r);
    r.operation = op;
    return r;
}

inline bool call(int fd, tunix_device_request& r) {
    return ioctl(fd, TUNIX_DEVICE_IOCTL, &r) == 0;
}

inline void check(bool ok, const char* reason) {
    if (!ok) {
        printf("device-user: FAILED %s errno=%d\n", reason, errno);
        fflush(stdout); // _exit deliberately skips libc stream cleanup.
        _exit(1);
    }
}

inline tunix_device_catalog catalog(int fd, uint64_t epoch = 0, uint64_t after = 0) {
    tunix_device_catalog r{};
    r.version = TUNIX_DEVICE_VERSION;
    r.size = sizeof(r);
    r.epoch = epoch;
    r.after = after;
    check(ioctl(fd, TUNIX_DEVICE_CATALOG_IOCTL, &r) == 0, "scoped catalog query");
    return r;
}

inline tunix_device_request select(unsigned operation, const tunix_device_catalog& entry) {
    auto r = request(operation);
    r.id = entry.record;
    r.epoch = entry.epoch;
    r.policy = entry.policy;
    return r;
}

// Qualification fixture chooses its first/second enumerated EDU; production
// launchers select a returned catalog record and reviewed policy explicitly.
inline tunix_device_request lease_request(int manager, unsigned candidate = 0) {
    auto entry = catalog(manager);
    while (candidate-- && entry.record) {
        entry = catalog(manager, entry.epoch, entry.record);
    }
    check(entry.record != 0, "catalog candidate exists");
    return select(TUNIX_DEVICE_LEASE, entry);
}

inline void failed_copy(int fd, tunix_device_request input) {
    auto* r = static_cast<tunix_device_request*>(
        mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    check(r != MAP_FAILED, "copyout scratch");
    *r = input;
    check(!mprotect(r, 4096, PROT_READ), "read-only result");
    check(ioctl(fd, TUNIX_DEVICE_IOCTL, r) == -1 && errno == EFAULT, "failed copyout rollback");
    check(!munmap(r, 4096), "copyout scratch release");
}

inline void failed_copy(int fd, unsigned operation) {
    failed_copy(fd, request(operation));
}

inline void reject_shared_claim(int ticket, unsigned flags) {
    void* stack = mmap(nullptr, 65536, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    check(stack != MAP_FAILED, "clone stack");
    const auto child = clone(
        [](void* argument) -> int {
            auto r = request(TUNIX_DEVICE_CLAIM);
            return !call(int(reinterpret_cast<uintptr_t>(argument)), r) && errno == EBUSY ? 0 : 1;
        },
        static_cast<char*>(stack) + 65536, flags | SIGCHLD,
        reinterpret_cast<void*>(uintptr_t(ticket)), nullptr, nullptr, nullptr);
    check(child >= 0, "shared ownership clone");
    int status;
    check(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status),
          "claim rejects shared process ownership");
    check(!munmap(stack, 65536), "clone stack release");
}

struct Device {
    int operating{-1}, irq{-1};
    volatile uint32_t* mmio{};
    volatile uint8_t* arena{};

    void claim(int ticket, bool start = true) {
        reject_shared_claim(ticket, TU_CLONE_VM);
        reject_shared_claim(ticket, TU_CLONE_FILES);
        failed_copy(ticket, TUNIX_DEVICE_CLAIM);
        auto r = request(TUNIX_DEVICE_CLAIM);
        r.version = 1; // Old PREPARE results had an independent DMA descriptor.
        check(!call(ticket, r) && errno == EINVAL, "obsolete device ABI rejected before claim");
        r = request(TUNIX_DEVICE_CLAIM);
        check(call(ticket, r), "claim");
        operating = r.descriptors[0];
        r = request(TUNIX_DEVICE_CLAIM);
        check(!call(ticket, r) && errno == EPERM, "one-use ticket");
        close(ticket);
        check(fork() == -1 && errno == EBUSY, "fork after claim rejected");
        check(fcntl(operating, F_SETFD, 0) == -1 && errno == EPERM, "mandatory CLOEXEC");
        const int copy = dup(operating);
        check(copy >= 0 && fcntl(copy, F_GETFD) == FD_CLOEXEC, "dup retains CLOEXEC");
        close(copy);
        // Exhaust the table through ordinary descriptors. A failed preparation
        // must release its arena, VAs, route and descriptor reservation so the
        // same grant can succeed with exactly one free slot afterward.
        int copies[TU_OPEN_MAX]; // Matches the kernel's current descriptor-table bound.
        unsigned count = 0;
        for (;;) {
            const int fd = dup(operating);
            if (fd < 0) {
                check(errno == EMFILE, "descriptor exhaustion");
                break;
            }
            check(count < TU_OPEN_MAX, "descriptor-table test bound");
            copies[count++] = fd;
        }
        check(count > 0, "descriptor pressure created");
        r = request(TUNIX_DEVICE_PREPARE);
        check(!call(operating, r) && errno == EMFILE, "prepare descriptor rollback");
        r = request(TUNIX_DEVICE_STATUS);
        check(call(operating, r) && r.state == TUNIX_DEVICE_PREPARING && !r.bytes,
              "failed prepare retains no DMA charge");
        close(copies[--count]);
        failed_copy(operating, TUNIX_DEVICE_PREPARE);
        r = request(TUNIX_DEVICE_STATUS);
        check(call(operating, r) && r.state == TUNIX_DEVICE_PREPARING && !r.bytes,
              "failed copyout retains no DMA charge");
        r = request(TUNIX_DEVICE_PREPARE);
        check(call(operating, r) && r.bytes == 8192 && r.argument == 0x1000 && !r.descriptors[1] &&
                  !r.descriptors[2],
              "prepare grant arena with one free descriptor");
        mmio = reinterpret_cast<volatile uint32_t*>(r.mapping[0]);
        arena = reinterpret_cast<volatile uint8_t*>(r.mapping[1]);
        irq = r.descriptors[0];
        check(dup(operating) == -1 && errno == EMFILE, "prepare publishes exactly one IRQ FD");
        while (count) {
            close(copies[--count]);
        }
        check(fcntl(irq, F_GETFD) == FD_CLOEXEC && fcntl(irq, F_SETFD, 0) == -1 && errno == EPERM,
              "IRQ retains mandatory CLOEXEC");
        r = request(TUNIX_DEVICE_PREPARE);
        check(!call(operating, r) && errno == EBUSY, "fixed arena cannot be prepared twice");
        printf("device-user: grant-owned arena and single-FD setup rollback passed\n");
        check(mprotect(const_cast<uint32_t*>(mmio), 4096, PROT_READ) == -1,
              "device protection controlled by grant");
        if (start) {
            activate();
        }
    }

    void activate() {
        auto r = request(TUNIX_DEVICE_ACTIVATE);
        check(call(operating, r), "activate");
        check((mmio[0] & 0xffff) == 0x00ed, "EDU identity");
        for (unsigned i = 0; i < 8192; ++i) {
            check(arena[i] == 0, "zeroed dedicated DMA arena");
        }
        check(write(1, const_cast<uint8_t*>(arena), 1) == -1 && errno == EFAULT,
              "generic copy rejects device backing");
    }

    bool transfer(bool to_memory, unsigned bytes) {
        auto* r = reinterpret_cast<volatile uint64_t*>(mmio);
        r[0x80 / 8] = to_memory ? 0x40000 : 0x1000;
        r[0x88 / 8] = to_memory ? 0x2000 : 0x40000;
        r[0x90 / 8] = bytes;
        r[0x98 / 8] = to_memory ? 7 : 5;
        pollfd event{irq, POLLIN, 0};
        if (poll(&event, 1, 3000) != 1 || event.revents != POLLIN || (r[0x98 / 8] & 1)) {
            return false;
        }
        auto status = request(TUNIX_DEVICE_STATUS);
        if (!call(irq, status) || status.state != TUNIX_DEVICE_ACTIVE) {
            return false;
        }
        mmio[0x64 / 4] = ~0u;
        auto arm = request(TUNIX_DEVICE_ARM);
        arm.argument = status.sequence;
        return call(irq, arm);
    }

    static bool transform(void* context, const uint8_t* input, uint32_t size, uint8_t* output) {
        auto& d = *static_cast<Device*>(context);
        if (!size || size > 4096) {
            return false;
        }
        for (unsigned i = 0; i < size; ++i) {
            d.arena[i] = input[i] ^ 0x5a;
            d.arena[4096 + i] = 0xa5;
        }
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        if (!d.transfer(false, size) || !d.transfer(true, size)) {
            // A timeout/terminal IRQ is not proof that DMA stopped. Do not return
            // the worker's slot for another command or publish a clean failure.
            // Kernel cleanup owns the arena; clients classify service loss UNKNOWN.
            auto revoke = request(TUNIX_DEVICE_REVOKE);
            (void)call(d.operating, revoke);
            _exit(1);
        }
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        for (unsigned i = 0; i < size; ++i) {
            output[i] = d.arena[4096 + i];
        }
        return true;
    }
};
}
