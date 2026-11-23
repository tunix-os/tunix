#include <mqueue.h>
#include <poll.h>
#include <tunix/capability.h>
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
    const char done[] = "userspace: POSIX priority queues passed\n";
    write(1, done, sizeof(done) - 1);
}
#endif
