// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <sys/msg.h>
#include <pthread.h>
#include <tunix/sysctl.h>
#include <limits.h>
#if TUNIX_SELF_TESTS
namespace {
void check(bool ok, const char* reason) {
    if (!ok) {
        write(2, "sysv-msg: FAILED ", 17);
        write(2, reason, strlen(reason));
        write(2, "\n", 1);
        _exit(95);
    }
}

struct Message {
    long type;
    uint64_t value;
};

void reap(pid_t child) {
    int status;
    check(waitpid(child, &status, 0) == child && !status, "child status");
}

void registry_growth() {
    const pid_t child = fork();
    check(child >= 0, "registry client fork");
    if (!child) {
        check(!setuid(22000), "ordinary registry client");
        constexpr int base = -0x224400;
        int ids[80]{};
        for (unsigned i = 0; i < sizeof(ids) / sizeof(ids[0]); ++i) {
            const int key = base + int(i);
            ids[i] = msgget(key, IPC_CREAT | IPC_EXCL | 0600);
            check(ids[i] >= 0 && msgget(key, 0600) == ids[i], "grow queue and key indexes");
        }
        for (unsigned i = 0; i < sizeof(ids) / sizeof(ids[0]); ++i) {
            check(!msgctl(ids[i], IPC_RMID, nullptr), "retire indexed queue");
            check(msgget(base + int(i), 0600) == -1 && errno == ENOENT, "key gone after removal");
        }
        _exit(0);
    }
    reap(child);
}

void registry_policy() {
    tunix_sysctl_request control{};
    control.version = TUNIX_SYSCTL_VERSION;
    control.bytes = sizeof(control);
    control.operation = TU_SYSCTL_READ;
    strcpy(control.name, "kern.sysv.msgmni");
    check(!tunix_sysctl(&control) && control.value == 32000, "read Linux queue count default");
    control.operation = TU_SYSCTL_WRITE;
    control.flags = 0;
    control.value = 1;
    check(!tunix_sysctl(&control), "lower system queue count");
    const int first = msgget(IPC_PRIVATE, 0600);
    check(first >= 0 && msgget(IPC_PRIVATE, 0600) == -1 && errno == ENOSPC,
          "queue count policy applies even to administrator");
    check(!msgctl(first, IPC_RMID, nullptr), "retire queue under count policy");
    const int second = msgget(IPC_PRIVATE, 0600);
    check(second >= 0 && second != first && !msgctl(second, IPC_RMID, nullptr),
          "registry capacity restored without identifier reuse");
    control.flags = 0;
    control.value = 32000;
    check(!tunix_sysctl(&control), "restore queue-count policy");
}

void payload_capacity(int queue) {
    struct Large {
        long type;
        char data[8193];
    } large{}, result{};

    large.type = LONG_MAX;
    memset(large.data, 0x71, sizeof(large.data));
    check(!msgsnd(queue, &large, 8192, IPC_NOWAIT), "full Linux-default payload");
    check(msgsnd(queue, &large, sizeof(large.data), IPC_NOWAIT) == -1 && errno == EINVAL,
          "default payload ceiling");
    check(msgrcv(queue, &result, sizeof(result.data), LONG_MIN, IPC_NOWAIT) == 8192 &&
              result.type == LONG_MAX && !memcmp(large.data, result.data, 8192),
          "large payload and LONG_MIN type selection");

    tunix_sysctl_request control{};
    control.version = TUNIX_SYSCTL_VERSION;
    control.bytes = sizeof(control);
    control.operation = TU_SYSCTL_READ;
    strcpy(control.name, "kern.sysv.msgmax");
    check(!tunix_sysctl(&control) && control.value == 8192, "inspect message maximum");
    control.operation = TU_SYSCTL_WRITE;
    control.flags = 0;
    control.value = sizeof(large.data);
    check(!tunix_sysctl(&control), "raise message maximum");
    check(!msgsnd(queue, &large, sizeof(large.data), IPC_NOWAIT) &&
              msgrcv(queue, &result, sizeof(result.data), 0, IPC_NOWAIT) == sizeof(large.data) &&
              !memcmp(large.data, result.data, sizeof(large.data)),
          "larger tuned payload");
    control.flags = 0;
    control.value = 8192;
    check(!tunix_sysctl(&control), "restore message maximum");
}

}

extern "C" void sysv_message_tests() {
    const int queue = msgget(0x123456, IPC_CREAT | IPC_EXCL | 0600);
    check(queue >= 0 && msgget(0x123456, 0600) == queue, "create and lookup");
    check(msgget(0x123456, IPC_CREAT | IPC_EXCL) == -1 && errno == EEXIST, "exclusive");
    Message message{3, 30};
    check(!msgsnd(queue, &message, 8, 0), "send type three");
    message = {1, 10};
    check(!msgsnd(queue, &message, 8, 0), "send type one");
    message = {2, 20};
    check(!msgsnd(queue, &message, 8, 0), "send type two");
    check(msgrcv(queue, &message, 8, -3, 0) == 8 && message.type == 1 && message.value == 10,
          "negative type selects lowest");
    check(msgrcv(queue, &message, 8, 3, 0) == 8 && message.type == 3, "exact type");
    check(msgrcv(queue, reinterpret_cast<void*>(1), 8, 0, IPC_NOWAIT) == -1 && errno == EFAULT,
          "bad receive leaves queue intact");
    check(msgrcv(queue, &message, 1, 0, IPC_NOWAIT) == -1 && errno == E2BIG,
          "small receive leaves queue intact");
    check(msgrcv(queue, &message, 8, 0, 0) == 8 && message.type == 2 && message.value == 20,
          "oldest remaining");
    check(msgrcv(queue, &message, 8, 0, IPC_NOWAIT) == -1 && errno == ENOMSG, "empty");
    message = {1, 0};
    check(!msgsnd(queue, &message, 8, 0) && msgrcv(queue, &message, 1, 0, MSG_NOERROR) == 1,
          "explicit truncation");
    message.type = 0;
    check(msgsnd(queue, &message, 0, 0) == -1 && errno == EINVAL, "positive type required");
    payload_capacity(queue);
    msqid_ds status{};
    check(!msgctl(queue, IPC_STAT, &status) && status.msg_qbytes == 16384, "default byte capacity");
    constexpr unsigned empty_capacity = 128;
    status.msg_qbytes = empty_capacity;
    check(!msgctl(queue, IPC_SET, &status), "set empty-record policy");
    message.type = 1;
    for (unsigned i = 0; i < empty_capacity; ++i)
        check(!msgsnd(queue, &message, 0, IPC_NOWAIT), "grow empty-record queue");
    check(msgsnd(queue, &message, 0, IPC_NOWAIT) == -1 && errno == EAGAIN, "empty record bound");
    for (unsigned i = 0; i < empty_capacity; ++i)
        check(msgrcv(queue, &message, 0, 0, 0) == 0, "empty record drain");
    status.msg_qbytes = 16384;
    check(!msgctl(queue, IPC_SET, &status), "restore queue capacity");
    const pid_t child = fork();
    check(child >= 0, "message fork");
    if (!child) {
        for (unsigned i = 0; i < 128; ++i) {
            check(msgrcv(queue, &message, 8, 1, 0) == 8 && message.value == i, "child request");
            message.type = 2;
            check(!msgsnd(queue, &message, 8, 0), "child reply");
        }
        check(!setgid(1001) && !setuid(1001), "drop credentials");
        check(msgget(0x123456, 0400) == -1 && errno == EACCES, "lookup permission");
        check(msgsnd(queue, &message, 8, IPC_NOWAIT) == -1 && errno == EACCES, "send permission");
        check(msgctl(queue, IPC_RMID, nullptr) == -1 && errno == EPERM, "remove permission");
        _exit(0);
    }
    for (unsigned i = 0; i < 128; ++i) {
        message = {1, i};
        check(!msgsnd(queue, &message, 8, 0) && msgrcv(queue, &message, 8, 2, 0) == 8 &&
                  message.value == i,
              "typed roundtrip");
    }
    reap(child);
    check(!msgctl(queue, IPC_STAT, &status) && !status.msg_qnum && !status.msg_cbytes &&
              status.msg_qbytes == 16384,
          "queue status");
    status.msg_qbytes = 8;
    check(!msgctl(queue, IPC_SET, &status), "bound queued bytes");
    message = {1, 100};
    check(!msgsnd(queue, &message, 8, 0) && msgsnd(queue, &message, 8, IPC_NOWAIT) == -1 &&
              errno == EAGAIN,
          "byte backpressure");
    check(msgrcv(queue, &message, 8, 0, 0) == 8, "byte quota drain");
    check(!msgctl(queue, IPC_RMID, nullptr), "remove");
    check(msgsnd(queue, &message, 8, IPC_NOWAIT) == -1 && errno == EINVAL, "stale identity");
    const int replacement = msgget(0x123456, IPC_CREAT | IPC_EXCL | 0600);
    check(replacement >= 0 && replacement != queue && !msgctl(replacement, IPC_RMID, nullptr),
          "name reuse preserves generation");
    registry_policy();
    registry_growth();
    const char done[] = "userspace: SysV typed messages passed\n";
    write(1, done, sizeof(done) - 1);
}
#endif
