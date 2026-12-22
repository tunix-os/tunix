// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <mqueue.h>
#include <poll.h>
#include <semaphore.h>
#include <stdio.h>
#include <limits.h>
#include <sys/resource.h>
#include <tunix/capability.h>
#include <tunix/sysctl.h>
#if TUNIX_SELF_TESTS
namespace {
void check(bool ok, const char* reason) {
    if (!ok) {
        write(2, "mqueue: FAILED ", 15);
        write(2, reason, strlen(reason));
        write(2, "\n", 1);
        _exit(96);
    }
}

void reap(pid_t child) {
    int status;
    check(waitpid(child, &status, 0) == child && !status, "child completion");
}

void capacity_checks() {
    mq_attr actual{};
    const int defaults = mq_open("/queue-defaults", O_CREAT | O_EXCL | O_RDWR, 0600u, nullptr);
    check(defaults >= 0 && !mq_getattr(defaults, &actual) && actual.mq_maxmsg == 10 &&
              actual.mq_msgsize == 8192,
          "Linux queue defaults");
    check(!mq_unlink("/queue-defaults") && !mq_close(defaults), "default queue cleanup");

    tunix_sysctl_request control{};
    control.version = TUNIX_SYSCTL_VERSION;
    control.bytes = sizeof(control);
    control.operation = TU_SYSCTL_READ;
    strcpy(control.name, "fs.mqueue.msg_default");
    check(!tunix_sysctl(&control) && control.value == 10, "inspect queue default");
    control.operation = TU_SYSCTL_WRITE;
    control.flags = 0;
    control.value = 5;
    check(!tunix_sysctl(&control), "set queue default");
    const int configured = mq_open("/queue-defaults", O_CREAT | O_EXCL | O_RDWR, 0600u, nullptr);
    check(configured >= 0 && !mq_getattr(configured, &actual) && actual.mq_maxmsg == 5,
          "new queue follows configured default");
    check(!mq_unlink("/queue-defaults") && !mq_close(configured), "configured queue cleanup");
    control.flags = 0;
    control.value = 10;
    check(!tunix_sysctl(&control), "restore queue default");

    mq_attr large{0, 65, 8192, 0};
    const int wide = mq_open("/queue-wide", O_CREAT | O_EXCL | O_RDWR | O_NONBLOCK, 0600u, &large);
    check(wide >= 0 && !mq_getattr(wide, &actual) && actual.mq_maxmsg == 65,
          "administrator can create a queue beyond the old message ceiling");
    char payload[8192], received[8192];
    memset(payload, 0x33, sizeof(payload));
    check(!mq_send(wide, payload, sizeof(payload), 32767), "send beyond old payload limit");
    for (unsigned i = 0; i < 64; ++i)
        check(!mq_send(wide, "", 0, 100), "fill messages beyond old array");
    check(mq_send(wide, "", 0, 0) == -1 && errno == EAGAIN, "explicit capacity still enforced");
    unsigned priority;
    check(mq_receive(wide, received, sizeof(received), &priority) == sizeof(received) &&
              priority == 32767 && !memcmp(payload, received, sizeof(payload)),
          "large payload and priority preserved");
    check(!mq_unlink("/queue-wide") && !mq_close(wide), "queued payload retirement");

    rlimit original{}, reduced{};
    check(!getrlimit(RLIMIT_MSGQUEUE, &original) && original.rlim_cur >= 32768,
          "read real-UID queue budget");
    reduced = original;
    reduced.rlim_cur = 32768;
    check(!setrlimit(RLIMIT_MSGQUEUE, &reduced), "lower queue accounting limit");
    mq_attr reservation{0, 2, 8192, 0};
    const int retained = mq_open("/queue-retained", O_CREAT | O_EXCL | O_RDWR, 0600u, &reservation);
    check(retained >= 0 && !mq_unlink("/queue-retained"), "unlinked queue retains reservation");
    check(mq_open("/queue-other", O_CREAT | O_EXCL | O_RDWR, 0600u, &reservation) == -1 &&
              errno == EMFILE,
          "pending UID budget includes unlinked queues");
    check(!mq_close(retained), "return retained reservation");
    const int reuse = mq_open("/queue-other", O_CREAT | O_EXCL | O_RDWR, 0600u, &reservation);
    check(reuse >= 0 && !mq_unlink("/queue-other") && !mq_close(reuse) &&
              !setrlimit(RLIMIT_MSGQUEUE, &original),
          "queue reservation reclaimed");

    char name[NAME_MAX + 3];
    memset(name, 'x', sizeof(name));
    name[0] = '/';
    name[NAME_MAX + 1] = 0;
    const int long_name = mq_open(name, O_CREAT | O_EXCL | O_RDWR, 0600u, &reservation);
    check(long_name >= 0 && !mq_unlink(name) && !mq_close(long_name), "full name component");
    name[NAME_MAX + 1] = 'x';
    name[NAME_MAX + 2] = 0;
    check(mq_open(name, O_CREAT | O_EXCL | O_RDWR, 0600u, &reservation) == -1 &&
              errno == ENAMETOOLONG,
          "reject oversized name component");

    const auto unprivileged = fork();
    check(unprivileged >= 0, "queue capacity credentials");
    if (!unprivileged) {
        check(!setuid(1004), "ordinary queue owner");
        check(mq_open("/queue-wide", O_CREAT | O_EXCL | O_RDWR, 0600u, &large) == -1 &&
                  errno == EINVAL,
              "ordinary queue capacity limit");
        mq_attr small{0, 1, 16, 0};
        for (unsigned i = 0; i < 75; ++i) {
            char label[32];
            snprintf(label, sizeof(label), "/many-queues-%u", i);
            const int fd = mq_open(label, O_CREAT | O_EXCL | O_RDWR, 0600u, &small);
            check(fd >= 0 && !mq_close(fd), "create beyond old namespace and UID queue limits");
        }
        for (unsigned i = 0; i < 75; ++i) {
            char label[32];
            snprintf(label, sizeof(label), "/many-queues-%u", i);
            const int fd = mq_open(label, O_RDONLY);
            check(fd >= 0 && !mq_unlink(label) && !mq_close(fd), "retire indexed queue");
        }
        _exit(0);
    }
    reap(unprivileged);
}

void notification_checks(mqd_t queue) {
    constexpr int signal = SIGRTMIN + 1;
    sigset_t mask, previous;
    sigemptyset(&mask);
    sigaddset(&mask, signal);
    check(!pthread_sigmask(SIG_BLOCK, &mask, &previous), "block notification signal");
    sigevent event{};
    event.sigev_notify = SIGEV_SIGNAL;
    event.sigev_signo = signal;
    event.sigev_value.sival_int = 85;
    char buffer[16];
    siginfo_t info;
    const timespec expired{};
    check(!mq_notify(queue, &event) && mq_notify(queue, &event) == -1 && errno == EBUSY,
          "only one notification per queue");
    check(!mq_send(queue, "a", 1, 0) && !mq_send(queue, "b", 1, 0) &&
              sigwaitinfo(&mask, &info) == signal && info.si_code == SI_MESGQ &&
              info.si_value.sival_int == 85 && sigtimedwait(&mask, &info, &expired) == -1 &&
              errno == EAGAIN,
          "empty-to-nonempty sends one payload");
    check(mq_receive(queue, buffer, sizeof(buffer), nullptr) == 1 &&
              mq_receive(queue, buffer, sizeof(buffer), nullptr) == 1,
          "drain the notified queue");

    struct Receiver {
        mqd_t queue;
        sem_t ready;
    } receiver{queue, {}};

    check(!sem_init(&receiver.ready, 0, 0) && !mq_notify(queue, &event),
          "rearm one-shot notification");
    pthread_t worker;
    check(!pthread_create(
              &worker, nullptr,
              [](void* argument) -> void* {
                  auto& receiver = *static_cast<Receiver*>(argument);
                  check(!sem_post(&receiver.ready), "receiver ready");
                  char bytes[16];
                  check(mq_receive(receiver.queue, bytes, sizeof(bytes), nullptr) == 1 &&
                            bytes[0] == 'c',
                        "waiting receiver consumes without notification");
                  return nullptr;
              },
              &receiver) &&
              !sem_wait(&receiver.ready),
          "create blocked receiver");
    const timespec settle{0, 5000000};
    check(!nanosleep(&settle, nullptr) && !mq_send(queue, "c", 1, 0) &&
              !pthread_join(worker, nullptr) && !sem_destroy(&receiver.ready) &&
              sigtimedwait(&mask, &info, &expired) == -1 && errno == EAGAIN,
          "prioritize a blocked receiver and retain registration");
    check(!mq_send(queue, "d", 1, 0) && sigwaitinfo(&mask, &info) == signal &&
              mq_receive(queue, buffer, sizeof(buffer), nullptr) == 1,
          "next unclaimed arrival consumes retained registration");

    const auto child = fork();
    check(child >= 0, "fork queue notification owner");
    if (!child) {
        check(!mq_notify(queue, &event), "child registers on shared description");
        _exit(0);
    }
    reap(child);
    const auto duplicate = dup(queue);
    check(duplicate >= 0 && !mq_notify(duplicate, &event) && !mq_close(duplicate) &&
              !mq_notify(queue, &event) && !mq_notify(queue, nullptr) &&
              !pthread_sigmask(SIG_SETMASK, &previous, nullptr),
          "owner exit, close and explicit removal retire notifications");
    puts("userspace: POSIX queue one-shot notifications and retirement passed");
}

void thread_notifications(mqd_t queue) {
    static unsigned callbacks;
    sigevent event{};
    event.sigev_notify = SIGEV_THREAD;
    event.sigev_notify_function = [](union sigval value) {
        check(pthread_self() && value.sival_int == 417, "queue callback identity and value");
        __atomic_fetch_add(&callbacks, 1, __ATOMIC_RELEASE);
    };
    event.sigev_value.sival_int = 417;
    check(!mq_notify(queue, &event) && mq_notify(queue, &event) == -1 && errno == EBUSY &&
              !mq_notify(queue, nullptr),
          "exclusive thread notification and withdrawal");
    const auto duplicate = dup(queue);
    check(duplicate >= 0 && !mq_notify(duplicate, &event) && !mq_close(duplicate),
          "closing description withdraws callback");
    check(!mq_notify(queue, &event), "register queue callback after withdrawal");
    const pid_t child = fork();
    check(child >= 0, "fork callback sender");
    if (!child) {
        check(!mq_send(queue, "n", 1, 0) && !mq_send(queue, "m", 1, 0),
              "send across process to queue callback");
        _exit(0);
    }
    reap(child);
    const timespec retry{0, 1000000};
    unsigned attempts = 0;
    while (!__atomic_load_n(&callbacks, __ATOMIC_ACQUIRE) && attempts++ < 1000)
        nanosleep(&retry, nullptr);
    char bytes[16];
    check(__atomic_load_n(&callbacks, __ATOMIC_ACQUIRE) == 1 &&
              mq_receive(queue, bytes, sizeof(bytes), nullptr) == 1 &&
              mq_receive(queue, bytes, sizeof(bytes), nullptr) == 1,
          "one callback for two arrivals after two withdrawals");
    puts("userspace: SIGEV_THREAD queue delivery and withdrawal passed");
}
}

extern "C" void posix_queue_tests() {
    mq_attr attr{0, 4, 16, 0};
    const mode_t previous = umask(0077);
    const auto queue = mq_open("/priority", O_CREAT | O_EXCL | O_RDWR | O_NONBLOCK, 0666u, &attr);
    check(queue >= 0 && umask(previous) == 0077, "create and umask");
    check(fcntl(queue, F_GETFD) == FD_CLOEXEC, "queue descriptor close-on-exec");
    check(mq_open("/priority", O_CREAT | O_EXCL | O_RDWR, 0600u, &attr) == -1 && errno == EEXIST,
          "exclusive create");
    const auto existing =
        mq_open("/priority", O_CREAT | O_RDONLY, 0600u, reinterpret_cast<mq_attr*>(1));
    check(existing >= 0, "existing queue ignores creation attributes");
    char buffer[16]{};
    check(mq_send(existing, buffer, 1, 0) == -1 && errno == EBADF, "open access restriction");
    check(!mq_close(existing), "close read-only descriptor");
    check(!mq_send(queue, "low", 4, 1) && !mq_send(queue, "first", 6, 5) &&
              !mq_send(queue, "second", 7, 5) && !mq_send(queue, "middle", 7, 3),
          "priority sends");
    check(mq_send(queue, "full", 5, 0) == -1 && errno == EAGAIN, "full queue");
    pollfd event{queue, POLLIN | POLLOUT, 0};
    check(poll(&event, 1, 0) == 1 && event.revents == POLLIN, "full readiness");
    unsigned priority;
    check(mq_receive(queue, buffer, 1, &priority) == -1 && errno == EMSGSIZE,
          "maximum buffer contract");
    check(mq_receive(queue, buffer, 16, reinterpret_cast<unsigned*>(1)) == -1 && errno == EFAULT,
          "priority copy failure preserves message");
    check(mq_receive(queue, buffer, 16, &priority) == 6 && priority == 5 && buffer[0] == 'f',
          "highest first");
    check(mq_receive(queue, buffer, 16, &priority) == 7 && priority == 5 && buffer[0] == 's',
          "equal priority FIFO");
    check(mq_receive(queue, buffer, 16, &priority) == 7 && priority == 3, "middle priority");
    check(mq_receive(queue, buffer, 16, &priority) == 4 && priority == 1, "lowest last");
    check(mq_receive(queue, buffer, 16, nullptr) == -1 && errno == EAGAIN, "empty queue");
    mq_attr old{}, current{};
    check(!mq_getattr(queue, &current) && current.mq_maxmsg == 4 && current.mq_msgsize == 16 &&
              !current.mq_curmsgs && current.mq_flags == O_NONBLOCK,
          "attributes");
    current.mq_flags = 0;
    check(!mq_setattr(queue, &current, &old) && old.mq_flags == O_NONBLOCK, "set blocking");
    timespec expired{};
    check(mq_clockreceive(queue, buffer, 16, nullptr, CLOCK_MONOTONIC, &expired) == -1 &&
              errno == ETIMEDOUT,
          "monotonic timeout");
    check(mq_timedreceive(queue, buffer, 16, nullptr, &expired) == -1 && errno == ETIMEDOUT,
          "realtime timeout");
    for (unsigned i = 0; i < 4; ++i)
        check(!mq_timedsend(queue, "x", 1, i, &expired), "available send wins expired timeout");
    check(mq_timedsend(queue, "x", 1, 0, &expired) == -1 && errno == ETIMEDOUT,
          "full queue realtime send timeout");
    for (unsigned i = 0; i < 4; ++i)
        check(mq_timedreceive(queue, buffer, 16, nullptr, &expired) == 1,
              "available receive wins expired timeout");
    notification_checks(queue);
    thread_notifications(queue);
    pid_t child = fork();
    check(child >= 0, "permission fork");
    if (!child) {
        check(!setgid(1001) && !setuid(1001), "drop credentials");
        check(mq_open("/priority", O_RDONLY) == -1 && errno == EACCES, "umask limits open");
        check(mq_unlink("/priority") == -1 && errno == EACCES, "unlink authority");
        // Existing description retains the authority admitted at open.
        check(!mq_send(queue, "inherited", 10, 7), "inherited descriptor authority");
        _exit(0);
    }
    check(mq_receive(queue, buffer, 16, &priority) == 10 && priority == 7, "process wake");
    reap(child);
    check(!mq_unlink("/priority") && mq_open("/priority", O_RDWR) == -1 && errno == ENOENT,
          "unlink hides name");
    check(!mq_send(queue, nullptr, 0, 0) && !mq_receive(queue, buffer, 16, nullptr),
          "unlinked descriptor and empty message");
    const auto replacement = mq_open("/priority", O_CREAT | O_EXCL | O_RDWR, 0600u, &attr);
    check(replacement >= 0 && !mq_send(replacement, "new", 4, 0), "new namespace generation");
    check(mq_clockreceive(queue, buffer, 16, nullptr, CLOCK_MONOTONIC, &expired) == -1 &&
              errno == ETIMEDOUT,
          "old queue remains independent");
    check(!mq_close(queue) && !mq_close(replacement) && !mq_unlink("/priority"), "cleanup");
    capacity_checks();
    const char done[] = "userspace: POSIX priority queues passed\n";
    write(1, done, sizeof(done) - 1);
}
#endif
