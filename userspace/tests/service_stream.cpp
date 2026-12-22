// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <tunix.h>
#include <tunix/service.h>
#include <tunix/stream_service.h>
#include <tunix/capability.h>
#include <poll.h>
#include <pthread.h>
#include <sys/socket.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include "../services/supervisor.hpp"

namespace {
void check(bool okay, const char* what) {
    if (okay)
        return;
    dprintf(2, "service-stream: FAILED %s errno=%d\n", what, errno);
    _exit(113);
}

void collect(pid_t child) {
    int status;
    check(child > 0 && waitpid(child, &status, 0) == child && WIFEXITED(status) &&
              !WEXITSTATUS(status),
          "child completion");
}

tunix_service_control_page* enroll(int fd) {
    tunix_service_binding request{
        1, sizeof(tunix_service_binding), TU_INTERFACE_STREAM, 0, fd, 0, 0, 0, 0, 0};
    check(!tunix_service_binding_control(TU_BINDING_ENROLL, &request), "stream enrollment");
    auto* control = reinterpret_cast<tunix_service_control_page*>(request.control);
    check(control && control->identity == request.identity && control->open, "protected identity");
    return control;
}

void readability(int fd, bool expected) {
    for (unsigned i = 0; i < 1000; ++i) {
        pollfd item{fd, POLLIN, 0};
        check(poll(&item, 1, 0) >= 0, "poll query");
        if (bool(item.revents & POLLIN) == expected)
            return;
        timespec delay{0, 1000000};
        nanosleep(&delay, nullptr);
    }
    check(false, "readiness follows shared consumption");
}

void transfer_rights(int fd) {
    int pair[2];
    check(!socketpair(AF_UNIX, SOCK_SEQPACKET, 0, pair), "transfer channel");
    const int source = dup(fd);
    const uint64_t rights = TU_RIGHT_READ | TU_RIGHT_POLL | TU_RIGHT_STAT | TU_RIGHT_TRANSFER;
    check(source >= 0 && !tunix_fd_rights_limit(source, rights), "transfer attenuation");
    alignas(cmsghdr) unsigned char control[CMSG_SPACE(sizeof(int))]{};
    char byte = 1;
    iovec vector{&byte, 1};
    msghdr message{};
    message.msg_iov = &vector;
    message.msg_iovlen = 1;
    message.msg_control = control;
    message.msg_controllen = sizeof(control);
    auto* header = CMSG_FIRSTHDR(&message);
    header->cmsg_len = CMSG_LEN(sizeof(int));
    header->cmsg_level = SOL_SOCKET;
    header->cmsg_type = SCM_RIGHTS;
    memcpy(CMSG_DATA(header), &source, sizeof(source));
    check(sendmsg(pair[0], &message, 0) == 1 && !close(source), "queue leaf description");
    memset(control, 0, sizeof(control));
    check(recvmsg(pair[1], &message, MSG_CMSG_CLOEXEC) == 1, "receive leaf description");
    int received = -1;
    header = CMSG_FIRSTHDR(&message);
    check(header && header->cmsg_len == CMSG_LEN(sizeof(int)), "received rights record");
    memcpy(&received, CMSG_DATA(header), sizeof(received));
    uint64_t actual = 0;
    check(!tunix_fd_rights_get(received, &actual) && actual == rights &&
              write(received, "x", 1) == -1 && errno == EPERM,
          "transfer cannot amplify authority");
    check(write(fd, "t", 1) == 1 && read(received, &byte, 1) == 1 && byte == 't',
          "transferred descriptor enrolls under own rights");
    close(received);
    close(pair[0]);
    close(pair[1]);
}

struct BlockingRead {
    int fd;
    unsigned started = 0;
    long result = 0;
    char byte = 0;
};

void* blocking_read(void* pointer) {
    auto& state = *static_cast<BlockingRead*>(pointer);
    __atomic_store_n(&state.started, 1u, __ATOMIC_RELEASE);
    state.result = read(state.fd, &state.byte, 1);
    return nullptr;
}

struct PendingWrite {
    int fd;
    long result = 0;
    int error = 0;
};

void* pending_write(void* pointer) {
    auto& state = *static_cast<PendingWrite*>(pointer);
    state.result = write(state.fd, "uncertain", 9);
    state.error = errno;
    return nullptr;
}

void crash_during_write(service::Supervisor& provider, int fd,
                        tunix_service_control_page* control) {
    check(!kill(provider.pid(), SIGSTOP), "stop provider before submission");
    int status;
    check(waitpid(provider.pid(), &status, WUNTRACED) == provider.pid() && WIFSTOPPED(status),
          "provider stopped");
    auto* request = reinterpret_cast<tunix_stream_request_page*>(control->request_address);
    const auto previous = __atomic_load_n(&request->sequence, __ATOMIC_ACQUIRE);
    PendingWrite state{fd};
    pthread_t writer;
    check(!pthread_create(&writer, nullptr, pending_write, &state), "pending writer");
    bool published = false;
    for (unsigned i = 0; i < 1000; ++i) {
        if (__atomic_load_n(&request->sequence, __ATOMIC_ACQUIRE) != previous) {
            published = true;
            break;
        }
        timespec delay{0, 1000000};
        nanosleep(&delay, nullptr);
    }
    check(published, "uncertain request published");
    check(!kill(provider.pid(), SIGKILL), "crash stopped provider");
    check(!pthread_join(writer, nullptr) && state.result == -1 && state.error == EIO,
          "published request fails without fallback replay");
    check(!provider.stop(5000), "collect crashed provider");
}

void limits_and_threads(int fd) {
    uint8_t block[256]{};
    for (unsigned i = 0; i < TU_STREAM_DEFAULT_BYTES / sizeof(block); ++i)
        check(write(fd, block, sizeof(block)) == 256, "fill buffer");
    check(write(fd, block, 1) == -1 && errno == EAGAIN, "full nonblocking buffer");
    for (unsigned i = 0; i < TU_STREAM_DEFAULT_BYTES / sizeof(block); ++i)
        check(read(fd, block, sizeof(block)) == 256, "drain buffer");
    check(!fcntl(fd, F_SETFL, 0), "blocking thread mode");
    BlockingRead state{fd};
    pthread_t worker;
    check(!pthread_create(&worker, nullptr, blocking_read, &state), "blocking reader thread");
    while (!__atomic_load_n(&state.started, __ATOMIC_ACQUIRE))
        sched_yield();
    check(write(fd, "w", 1) == 1, "wake reader through shared provider");
    check(!pthread_join(worker, nullptr) && state.result == 1 && state.byte == 'w',
          "readiness and same-process thread progress");
    check(!fcntl(fd, F_SETFL, O_NONBLOCK), "restore thread flags");
}

#if TUNIX_STREAM_TEST
void* burst_writer(void* pointer) {
    const uint8_t byte = TU_STREAM_TEST_BYTE;
    const auto fd = intptr_t(pointer);
    check(tunix_syscall6(TU_WRITE, fd, uintptr_t(&byte), 1, 0, 0, 0) == 1,
          "copied request published while provider holds replies");
    return nullptr;
}

void broker_growth(int fd) {
    pthread_t workers[TU_STREAM_TEST_BURST];
    for (auto& worker : workers)
        check(
            !pthread_create(&worker, nullptr, burst_writer, reinterpret_cast<void*>(intptr_t(fd))),
            "start copied broker pressure writer");
    for (auto worker : workers)
        check(!pthread_join(worker, nullptr), "collect copied broker pressure writer");
    uint8_t bytes[TU_STREAM_TEST_BURST];
    check(read(fd, bytes, sizeof(bytes)) == sizeof(bytes), "drain copied request burst");
    for (auto byte : bytes)
        check(byte == TU_STREAM_TEST_BYTE, "copied request data");
    puts("service-stream: 48 simultaneously fetched copied requests passed");
}
#endif

void binding_growth(int fd) {
    const auto child = fork();
    if (!child) {
        int held[80];
        for (auto& slot : held) {
            const int copy = dup(fd);
            check(copy >= 0, "capacity descriptor");
            tunix_service_binding request{
                1, sizeof(tunix_service_binding), TU_INTERFACE_STREAM, 0, copy, 0, 0, 0, 0, 0};
            check(!tunix_service_binding_control(TU_BINDING_ENROLL, &request),
                  "enroll beyond the old stream registry size");
            char byte;
            check(write(copy, "b", 1) == 1 && read(copy, &byte, 1) == 1 && byte == 'b',
                  "grown stream registry retains direct I/O");
            slot = copy;
        }
        for (auto copy : held)
            close(copy);
        _exit(0);
    }
    collect(child);
}

}

extern "C" void service_stream_tests() {
    check(tunix_stream_service(TU_STREAM_BIND, nullptr) == -1 && errno == EPERM,
          "init cannot impersonate signed stream role");
    service::Supervisor provider(TU_ROLE_STREAM);
    check(!provider.start(5000), "controlled provider startup");
    const int null = open("/dev/null", O_RDWR);
    check(null >= 0 && tunix_stream_open(null, O_RDWR) == -1, "ordinary descriptor is no scope");
    close(null);
    const int fd = tunix_stream_open(provider.scope(), O_RDWR | O_NONBLOCK);
    check(fd >= 0, "scoped real stream descriptor");
    const auto adapter_child = fork();
    check(adapter_child >= 0, "adapter child fork");
    if (!adapter_child) {
        char number[24];
        snprintf(number, sizeof(number), "%d", fd);
        char* args[]{const_cast<char*>("child"), const_cast<char*>("service-adapter"), number,
                     nullptr};
        execv("/bin/child", args);
        _exit(114);
    }
    collect(adapter_child);
    char out[32]{};
    check(read(fd, out, sizeof(out)) == -1 && errno == EAGAIN, "empty nonblocking stream");
    auto* control = enroll(fd);
    const auto* response =
        reinterpret_cast<const tunix_stream_response_page*>(control->response_address);
    auto sequence = __atomic_load_n(&response->sequence, __ATOMIC_ACQUIRE);
    check(write(fd, "hello", 5) == 5, "shared write");
    check(__atomic_load_n(&response->sequence, __ATOMIC_ACQUIRE) > sequence,
          "libc dispatch used shared page");
    readability(fd, true);
    check(read(fd, reinterpret_cast<void*>(1), 5) == -1 && errno == EFAULT,
          "failed shared destination is canceled");
    check(read(fd, out, sizeof(out)) == 5 && !memcmp(out, "hello", 5), "canceled bytes preserved");
    readability(fd, false);
    sequence = response->sequence;
    check(tunix_syscall6(TU_WRITE, fd, uintptr_t("raw"), 3, 0, 0, 0) == 3 &&
              response->sequence == sequence,
          "raw syscall uses copied path");
    check(tunix_syscall6(TU_READ, fd, 1, 3, 0, 0, 0) == -EFAULT, "failed native copy canceled");
    check(tunix_syscall6(TU_READ, fd, uintptr_t(out), sizeof(out), 0, 0, 0) == 3 &&
              !memcmp(out, "raw", 3),
          "native read preserved bytes");
    const auto parent_binding = control->identity;
    const auto child = tunix_syscall6(TU_FORK, 0, 0, 0, 0, 0, 0);
    if (!child) {
        check(!control->open, "inert inherited stream mapping");
        tunix_service_binding release{
            1, sizeof(release), TU_INTERFACE_STREAM, 0, -1, 0, parent_binding, 0, 0, 0};
        check(tunix_service_binding_control(TU_BINDING_RELEASE, &release) == -1 && errno == ENOENT,
              "child cannot release parent binding identity");
        check(write(fd, "fork", 4) == 4, "fork re-enrollment");
        check(read(fd, out, sizeof(out)) == 4 && !memcmp(out, "fork", 4), "fork stream roundtrip");
        _exit(0);
    }
    collect(pid_t(child));
    transfer_rights(fd);
    limits_and_threads(fd);
    const auto exec_child = fork();
    if (!exec_child) {
        char number[16];
        snprintf(number, sizeof(number), "%d", fd);
        char path[] = "/bin/child", operation[] = "service-stream";
        char* args[]{path, operation, number, nullptr};
        execv(path, args);
        _exit(114);
    }
    collect(exec_child);
    const auto confined = fork();
    if (!confined) {
        check(!tunix_syscall6(TU_CAP_ENTER, 0, 0, 0, 0, 0, 0), "enter capability mode");
        const int local = tunix_stream_open(provider.scope(), O_RDWR | O_NONBLOCK);
        check(local >= 0 && write(local, "cap", 3) == 3 && read(local, out, sizeof(out)) == 3 &&
                  !memcmp(out, "cap", 3),
              "explicit scope and descriptor authority survive confinement");
        close(local);
        _exit(0);
    }
    collect(confined);
    binding_growth(fd);
    puts("service-stream: 80 active client bindings passed");
#if TUNIX_STREAM_TEST
    broker_growth(fd);
#endif
    const int copy = dup(fd);
    check(copy >= 0 && !tunix_fd_rights_limit(copy, TU_RIGHT_READ | TU_RIGHT_POLL | TU_RIGHT_STAT),
          "descriptor attenuation");
    auto* limited = enroll(copy);
    check(!(limited->rights & TU_RIGHT_WRITE) && write(copy, "x", 1) == -1 && errno == EPERM,
          "fallback cannot recover write authority");
    auto* request = reinterpret_cast<tunix_stream_request_page*>(limited->request_address);
    request->operation = TU_STREAM_WRITE;
    request->size = 1;
    request->data[0] = 'x';
    const auto sent = __atomic_add_fetch(&request->sequence, 1u, __ATOMIC_RELEASE);
    tunix_service_binding wait{
        1, sizeof(tunix_service_binding), TU_INTERFACE_STREAM, 0, -1, 0, limited->identity, 0, sent,
        0};
    check(!tunix_service_binding_control(TU_BINDING_WAIT, &wait) &&
              reinterpret_cast<const tunix_stream_response_page*>(limited->response_address)
                      ->result == -EPERM,
          "provider rejects raw shared operation beyond rights");
    check(!close(copy) && !limited->open, "attenuated binding retired");
    control = enroll(fd);
    check(!fcntl(fd, F_SETFL, 0) && !control->open, "flags retire generic binding");
    check(write(fd, "flags", 5) == 5 && read(fd, out, sizeof(out)) == 5, "blocking roundtrip");
    check(!fcntl(fd, F_SETFL, O_NONBLOCK), "restore nonblocking");
    control = enroll(fd);
    crash_during_write(provider, fd, control);
    check(!control->open && read(fd, out, 1) == -1 && errno == EIO,
          "crash closes old direct and copied routes");
    pollfd failed{fd, POLLIN | POLLOUT, 0};
    check(poll(&failed, 1, 0) == 1 && (failed.revents & POLLHUP), "crash readiness");
    check(!provider.start(5000), "explicit provider restart");
    check(write(fd, "old", 3) == -1 && errno == EIO, "old descriptor never retargets");
    const int fresh = tunix_stream_open(provider.scope(), O_RDWR | O_NONBLOCK);
    check(fresh >= 0 && write(fresh, "new", 3) == 3 && read(fresh, out, sizeof(out)) == 3 &&
              !memcmp(out, "new", 3),
          "fresh descriptor uses replacement");
    check(!close(fresh) && !close(fd) && !provider.stop(5000), "stream cleanup");
    puts("userspace: service stream dispatch/authority/lifetime passed");
}
