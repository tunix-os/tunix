#include <sys/msg.h>
#include <pthread.h>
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
    message.type = 1;
    for (unsigned i = 0; i < 64; ++i)
        check(!msgsnd(queue, &message, 0, IPC_NOWAIT), "empty record quota fill");
    check(msgsnd(queue, &message, 0, IPC_NOWAIT) == -1 && errno == EAGAIN, "empty record bound");
    for (unsigned i = 0; i < 64; ++i)
        check(msgrcv(queue, &message, 0, 0, 0) == 0, "empty record drain");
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
    msqid_ds status{};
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
    const char done[] = "userspace: SysV typed messages passed\n";
    write(1, done, sizeof(done) - 1);
}
#endif
