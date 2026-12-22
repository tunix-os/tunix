// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <tunix.h>
#include <sys/uio.h>
#include <sys/socket.h>
#include <sys/select.h>
#include <poll.h>
#include <stdio.h>
#include <pthread.h>
#include <unistd.h>
#include <string.h>
#if TUNIX_SELF_TESTS
namespace {
void check(bool value, const char* what) {
    if (!value) {
        printf("libc I/O: FAILED %s errno=%d\n", what, errno);
        _exit(107);
    }
}

volatile unsigned caught = 0;
volatile sigset_t handler_mask = 0;

void handler(int) {
    sigset_t mask;
    sigprocmask(SIG_SETMASK, nullptr, &mask);
    handler_mask = mask;
    caught = caught + 1;
}

void* interrupt(void* pointer) {
    timespec delay{0, 1000000};
    nanosleep(&delay, nullptr);
    check(!tgkill(getpid(), *static_cast<pid_t*>(pointer), SIGUSR1), "targeted wake signal");
    return nullptr;
}
}

extern "C" void libc_io_tests() {
    check(sysconf(_SC_IOV_MAX) == IOV_MAX, "vector limit query");
    int pair[2];
    check(!pipe2(pair, O_NONBLOCK), "vector pipe");
    char a[] = "abc", b[] = "def", output[8]{};
    iovec input[]{{a, 3}, {nullptr, 0}, {b, 3}}, receive[]{{output, 2}, {output + 2, 4}};
    check(writev(pair[1], input, 3) == 6 && readv(pair[0], receive, 2) == 6 &&
              !memcmp(output, "abcdef", 6),
          "scatter gather bytes");
    check(writev(-1, input, 0) == -1 && errno == EBADF, "zero vector descriptor check");
    check(writev(pair[1], input, -1) == -1 && errno == EINVAL, "negative vector count");
    check(writev(pair[1], input, IOV_MAX + 1) == -1 && errno == EINVAL, "vector bound");
    static iovec wide[IOV_MAX];
    wide[IOV_MAX - 1] = {a, 3};
    check(writev(pair[1], wide, IOV_MAX) == 3 && read(pair[0], output, 3) == 3 &&
              !memcmp(output, a, 3),
          "full scatter/gather vector");
    iovec overflow{a, SIZE_MAX};
    check(writev(pair[1], &overflow, 1) == -1 && errno == EINVAL, "aggregate overflow");
    check(writev(pair[1], nullptr, 1) == -1 && errno == EFAULT, "vector table fault");
    check(writev(pair[1], input, 0) == 0, "zero vectors");
    check(write(pair[1], a, 3) == 3, "short read setup");
    memset(output, 'z', sizeof(output));
    check(readv(pair[0], receive, 2) == 3 && !memcmp(output, "abcz", 4), "short vector read");
    check(preadv(pair[0], receive, 2, 0) == -1 && errno == ESPIPE, "positioned pipe refusal");
    close(pair[0]);
    close(pair[1]);
    check(!socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK, 0, pair), "packet pair");
    check(writev(pair[0], input, 3) == 6 && readv(pair[1], receive, 2) == 6 &&
              !memcmp(output, "abcdef", 6),
          "vector single packet");
    msghdr message{};
    message.msg_iov = wide;
    message.msg_iovlen = IOV_MAX;
    check(sendmsg(pair[0], &message, 0) == 3 && recvmsg(pair[1], &message, 0) == 3,
          "full vector remains one socket message");
    check(readv(pair[1], receive, 2) == -1 && errno == EAGAIN, "packet consumed once");
    close(pair[0]);
    close(pair[1]);

    struct sigaction action{}, old_action;
    action.sa_handler = handler;
    action.sa_flags = SA_RESTART;
    check(!sigaction(SIGUSR1, &action, &old_action), "install handler");
    const sigset_t blocked = (1ull << (SIGUSR1 - 1)) | (1ull << (SIGUSR2 - 1));
    const sigset_t temporary = 0;
    sigset_t previous, observed;
    check(!sigprocmask(SIG_BLOCK, &blocked, &previous), "block signals");
    for (unsigned round = 0; round < 32; ++round) {
        const auto before = caught;
        check(!tgkill(getpid(), gettid(), SIGUSR1), "queue blocked signal");
        const timespec limit{0, 50000000};
        const auto result = round & 1 ? ppoll(nullptr, 0, &limit, &temporary)
                                      : pselect(0, nullptr, nullptr, nullptr, &limit, &temporary);
        check(result == -1 && errno == EINTR && caught == before + 1, "atomic pending delivery");
        check(!(handler_mask & (1ull << (SIGUSR2 - 1))), "handler uses temporary mask");
        check(!sigprocmask(SIG_SETMASK, nullptr, &observed) && (observed & blocked) == blocked,
              "original mask restored after handler");
        check(limit.tv_sec == 0 && limit.tv_nsec == 50000000, "timeout unchanged");
    }
    pthread_t sender;
    auto tid = gettid();
    check(!pthread_create(&sender, nullptr, interrupt, &tid), "spawn wake signal");
    const timespec limit{1, 0};
    check(ppoll(nullptr, 0, &limit, &temporary) == -1 && errno == EINTR, "signal during wait");
    check(!pthread_join(sender, nullptr), "join sender");
    const timespec tiny{0, 1000}, invalid{0, 1000000000};
    check(!ppoll(nullptr, 0, &tiny, &temporary), "nanosecond timeout");
    check(!sigprocmask(SIG_SETMASK, nullptr, &observed) && (observed & blocked) == blocked,
          "mask restored on timeout");
    check(ppoll(nullptr, 0, &invalid, &temporary) == -1 && errno == EINVAL, "invalid timeout");
    check(ppoll(nullptr, 0, &tiny, reinterpret_cast<sigset_t*>(1)) == -1 && errno == EFAULT,
          "invalid signal-mask copy");
    check(!pipe(pair), "pselect readiness pipe");
    check(write(pair[1], a, 3) == 3, "pselect readiness setup");
    fd_set reads;
    FD_ZERO(&reads);
    FD_SET(pair[0], &reads);
    check(pselect(pair[0] + 1, &reads, nullptr, nullptr, &limit, &temporary) == 1 &&
              FD_ISSET(pair[0], &reads),
          "pselect read readiness");
    check(!sigprocmask(SIG_SETMASK, nullptr, &observed) && (observed & blocked) == blocked,
          "mask restored on readiness");
    auto* fault = static_cast<pollfd*>(
        mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    check(fault != MAP_FAILED, "copyout fault mapping");
    *fault = {pair[0], POLLIN, 0};
    check(!mprotect(fault, 4096, PROT_READ), "copyout fault protection");
    check(ppoll(fault, 1, &limit, &temporary) == -1 && errno == EFAULT, "poll copyout fault");
    check(!sigprocmask(SIG_SETMASK, nullptr, &observed) && (observed & blocked) == blocked,
          "mask restored after copyout failure");
    check(!munmap(fault, 4096), "release fault mapping");
    close(pair[0]);
    close(pair[1]);
    FD_ZERO(&reads);
    FD_SET(255, &reads);
    check(pselect(256, &reads, nullptr, nullptr, &limit, &temporary) == -1 && errno == EBADF,
          "pselect invalid descriptor");
    check(!sigprocmask(SIG_SETMASK, nullptr, &observed) && (observed & blocked) == blocked,
          "mask restored after admission failure");
    check(!sigprocmask(SIG_SETMASK, &previous, nullptr) &&
              !sigaction(SIGUSR1, &old_action, nullptr),
          "restore signals");
    puts("userspace: vectored I/O and atomic signal-mask waits passed");
}
#endif
