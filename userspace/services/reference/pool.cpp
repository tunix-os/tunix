// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "pool.hpp"
#include <tunix/ipc.h>
#include <tunix/capability.h>
#include <sys/socket.h>

namespace service_reference {
namespace {
#if TUNIX_SELF_TESTS
thread_local unsigned failure_countdown;

bool injected_failure() {
    if (failure_countdown && !--failure_countdown) {
        errno = ENOMEM;
        return true;
    }
    return false;
}
#else
constexpr bool injected_failure() {
    return false;
}
#endif
constexpr uint64_t output_rights = TU_RIGHT_MAP_READ | TU_RIGHT_STAT | TU_RIGHT_TRANSFER;
constexpr uint64_t input_rights = output_rights | TU_RIGHT_MAP_WRITE;

bool geometry(uint32_t slots, uint32_t bytes) {
    return slots && slots <= max_slots && bytes && bytes <= max_slot_bytes;
}

int failure(int error) {
    errno = error;
    return -1;
}
}

#if TUNIX_SELF_TESTS
void pool_test_fail_after(unsigned operation) {
    failure_countdown = operation;
}
#endif

SharedPool::~SharedPool() {
    reset();
}

void SharedPool::reset() {
    for (unsigned i = 0; i < 2; ++i) {
        if (view_[i]) {
            munmap(view_[i], size_);
            view_[i] = nullptr;
        }
        if (fd_[i] >= 0) {
            close(fd_[i]);
            fd_[i] = -1;
        }
    }
    size_ = slots_ = stride_ = 0;
}

int SharedPool::map(uint32_t slots, uint32_t bytes, bool server) {
    slots_ = slots;
    stride_ = (bytes + 4095u) & ~4095u;
    size_ = size_t(slots) * stride_;
    server_ = server;
    for (unsigned i = 0; i < 2; ++i) {
        const int permissions = PROT_READ | ((server ? i == 1 : i == 0) ? PROT_WRITE : 0);
        void* address = injected_failure()
                            ? MAP_FAILED
                            : mmap(nullptr, size_, permissions, MAP_SHARED, fd_[i], 0);
        if (address == MAP_FAILED) {
            const int error = errno;
            reset();
            return failure(error);
        }
        view_[i] = static_cast<uint8_t*>(address);
    }
    return 0;
}

int SharedPool::create(uint32_t slots, uint32_t bytes) {
    if (fd_[0] >= 0 || fd_[1] >= 0 || !geometry(slots, bytes)) {
        return failure(EINVAL);
    }
    const size_t total = size_t(slots) * ((bytes + 4095u) & ~4095u);
    for (unsigned i = 0; i < 2; ++i) {
        fd_[i] = injected_failure() ? -1 : tunix_shm_create(total, O_CLOEXEC);
        if (fd_[i] < 0 || injected_failure() || tunix_shm_add_seals(fd_[i], TU_SHM_SEAL_SEAL)) {
            const int error = errno;
            reset();
            return failure(error);
        }
    }
    // Establish service mappings before attenuation. Descriptor restriction does
    // not revoke the existing writable service output mapping.
    if (map(slots, bytes, true)) {
        return -1;
    }
    if (injected_failure() || tunix_fd_rights_limit(fd_[0], input_rights) || injected_failure() ||
        tunix_fd_rights_limit(fd_[1], output_rights)) {
        const int error = errno;
        reset();
        return failure(error);
    }
    return 0;
}

int SharedPool::adopt(int input, int output, uint32_t slots, uint32_t bytes) {
    if (fd_[0] >= 0 || fd_[1] >= 0 || !geometry(slots, bytes) || input < 0 || output < 0 ||
        input == output) {
        if (input >= 0) {
            close(input);
        }
        if (output >= 0 && output != input) {
            close(output);
        }
        return failure(EINVAL);
    }
    fd_[0] = input;
    fd_[1] = output;
    struct stat information[2]{};
    const size_t total = size_t(slots) * ((bytes + 4095u) & ~4095u);
    for (unsigned i = 0; i < 2; ++i) {
        uint64_t rights = 0;
        if (tunix_fd_rights_get(fd_[i], &rights) || rights != (i ? output_rights : input_rights) ||
            fstat(fd_[i], &information[i]) || information[i].st_size != off_t(total) ||
            tunix_shm_get_seals(fd_[i]) != TU_SHM_SEAL_SEAL ||
            fcntl(fd_[i], F_GETFD) != FD_CLOEXEC) {
            reset();
            return failure(EINVAL);
        }
    }
    if (information[0].st_ino == information[1].st_ino) {
        reset();
        return failure(EINVAL);
    }
    return map(slots, bytes, false);
}

const uint8_t* SharedPool::input(unsigned slot) const {
    return slot < slots_ ? view_[0] + size_t(slot) * stride_ : nullptr;
}

const uint8_t* SharedPool::output(unsigned slot) const {
    return slot < slots_ ? view_[1] + size_t(slot) * stride_ : nullptr;
}

uint8_t* SharedPool::writable_input(unsigned slot) {
    return !server_ ? const_cast<uint8_t*>(input(slot)) : nullptr;
}

uint8_t* SharedPool::writable_output(unsigned slot) {
    return server_ ? const_cast<uint8_t*>(output(slot)) : nullptr;
}

ssize_t send_pool_offer(int endpoint, const Setup& offer, const SharedPool& pool) {
    uint8_t bytes[setup_size];
    if (offer.kind != SetupKind::offer || offer.transport != Transport::shared ||
        pool.descriptor(0) < 0 || pool.descriptor(1) < 0 ||
        !encode_setup(offer, bytes, sizeof(bytes))) {
        return failure(EINVAL);
    }
    alignas(cmsghdr) uint8_t control[CMSG_SPACE(2 * sizeof(int))]{};
    iovec vector{bytes, sizeof(bytes)};
    msghdr message{};
    message.msg_iov = &vector;
    message.msg_iovlen = 1;
    message.msg_control = control;
    message.msg_controllen = sizeof(control);
    auto* header = CMSG_FIRSTHDR(&message);
    header->cmsg_len = CMSG_LEN(2 * sizeof(int));
    header->cmsg_level = SOL_SOCKET;
    header->cmsg_type = SCM_RIGHTS;
    const int descriptors[]{pool.descriptor(0), pool.descriptor(1)};
    memcpy(CMSG_DATA(header), descriptors, sizeof(descriptors));
    return sendmsg(endpoint, &message, MSG_DONTWAIT | MSG_NOSIGNAL);
}

int receive_pool_offer(int endpoint, const Setup& requested, Setup& offer, SharedPool& pool) {
    uint8_t bytes[setup_size];
    alignas(cmsghdr) uint8_t control[CMSG_SPACE(2 * sizeof(int))]{};
    iovec vector{bytes, sizeof(bytes)};
    msghdr message{};
    message.msg_iov = &vector;
    message.msg_iovlen = 1;
    message.msg_control = control;
    message.msg_controllen = sizeof(control);
    const ssize_t count = recvmsg(endpoint, &message, MSG_DONTWAIT | MSG_CMSG_CLOEXEC);
    if (count < 0) {
        return -1;
    }
    int descriptors[2]{-1, -1};
    unsigned installed = 0;
    bool valid = true;
    for (auto* header = CMSG_FIRSTHDR(&message); header; header = CMSG_NXTHDR(&message, header)) {
        if (header->cmsg_level != SOL_SOCKET || header->cmsg_type != SCM_RIGHTS ||
            header->cmsg_len < CMSG_LEN(0) || (header->cmsg_len - CMSG_LEN(0)) % sizeof(int)) {
            valid = false;
            break;
        }
        const size_t number = (header->cmsg_len - CMSG_LEN(0)) / sizeof(int);
        for (size_t i = 0; i < number; ++i) {
            int descriptor;
            memcpy(&descriptor, CMSG_DATA(header) + i * sizeof(int), sizeof(int));
            if (installed < 2) {
                descriptors[installed++] = descriptor;
            } else {
                close(descriptor);
                valid = false;
            }
        }
    }
    Setup decoded{};
    if (!valid || installed != 2 || count != setup_size ||
        (message.msg_flags & (MSG_TRUNC | MSG_CTRUNC)) ||
        !decode_setup(bytes, sizeof(bytes), decoded) || decoded.kind != SetupKind::offer ||
        decoded.transport != Transport::shared ||
        decoded.identity.instance != requested.identity.instance ||
        decoded.slots > requested.slots || decoded.payload_bytes > requested.payload_bytes) {
        for (int fd : descriptors) {
            if (fd >= 0) {
                close(fd);
            }
        }
        return failure(EINVAL);
    }
    if (pool.adopt(descriptors[0], descriptors[1], decoded.slots, decoded.payload_bytes)) {
        return -1;
    }
    offer = decoded;
    return 0;
}
}
