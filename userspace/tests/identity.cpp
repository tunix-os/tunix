#include <sys/sem.h>
#if TUNIX_SELF_TESTS
namespace {
void check(bool okay, const char* text) {
    if (okay)
        return;
    write(2, "identity: FAILED ", 17);
    write(2, text, strlen(text));
    write(2, "\n", 1);
    _exit(94);
}

void byte(int fd, bool output) {
    char value = 0;
    check((output ? write(fd, &value, 1) : read(fd, &value, 1)) == 1, "pipe handoff");
}

void reap(pid_t pid) {
    int status;
    check(waitpid(pid, &status, 0) == pid && !status, "child status");
}
}

extern "C" void identity_tests() {
    const int set = semget(IPC_PRIVATE, 1, 0600);
    check(set >= 0, "create undo set");
    int ready[2], gate[2];
    check(!pipe(ready) && !pipe(gate), "pipes");
    pid_t children[40];
    for (auto& child : children) {
        child = fork();
        check(child >= 0, "more than 32 live processes");
        if (!child) {
            sembuf operation{0, 1, SEM_UNDO};
            check(!semop(set, &operation, 1), "more than 32 sparse undo owners");
            byte(ready[1], true);
            byte(gate[0], false);
            _exit(0);
        }
    }
    for (unsigned i = 0; i < 40; ++i)
        byte(ready[0], false);
    check(semctl(set, 0, GETVAL) == 40, "all live undo adjustments");
    for (unsigned i = 0; i < 40; ++i)
        byte(gate[1], true);
    for (auto child : children)
        reap(child);
    check(!semctl(set, 0, GETVAL), "all exit adjustments reclaimed");
    check(!semctl(set, 0, IPC_RMID), "remove undo set");
    close(ready[0]);
    close(ready[1]);
    close(gate[0]);
    close(gate[1]);

    const auto reused = fork();
    check(reused >= 0, "reuse fork");
    if (!reused)
        _exit(0);
    bool found = false;
    for (auto child : children)
        found |= child == reused;
    check(found, "released PID is reused");
    reap(reused);

    int leader_gate[2], member_gate[2];
    check(!pipe(leader_gate) && !pipe(member_gate), "group gates");
    const auto leader = fork();
    check(leader >= 0, "group leader fork");
    if (!leader) {
        byte(leader_gate[0], false);
        _exit(0);
    }
    check(!setpgid(leader, leader), "create process group");
    const auto member = fork();
    check(member >= 0, "group member fork");
    if (!member) {
        byte(member_gate[0], false);
        _exit(0);
    }
    check(!setpgid(member, leader), "join process group");
    byte(leader_gate[1], true);
    reap(leader);
    check(getpgid(member) == leader && !kill(-leader, 0), "leaderless group remains indexed");
    int status;
    check(!waitpid(-leader, &status, WNOHANG), "group child wait index");
    for (unsigned i = 0; i < 8; ++i) {
        auto child = fork();
        check(child >= 0, "group reservation churn");
        if (!child)
            _exit(0);
        check(child != leader, "PGID reserves leader identity");
        reap(child);
    }
    byte(member_gate[1], true);
    check(waitpid(-leader, &status, 0) == member && !status, "group wait consumes final member");
    const auto after_group = fork();
    check(after_group >= 0, "released group fork");
    if (!after_group)
        _exit(0);
    check(after_group == leader, "empty group releases identity");
    reap(after_group);
    close(leader_gate[0]);
    close(leader_gate[1]);
    close(member_gate[0]);
    close(member_gate[1]);
    int ancestry[2], orphan_gate[2], replacement_gate[2];
    check(!pipe(ancestry) && !pipe(orphan_gate) && !pipe(replacement_gate), "ancestry pipes");
    const auto parent = fork();
    check(parent >= 0, "orphan parent fork");
    if (!parent) {
        const auto orphan = fork();
        check(orphan >= 0, "orphan fork");
        if (!orphan) {
            byte(orphan_gate[0], false);
            check(getppid() == 1, "reparenting uses stable parent ownership");
            _exit(0);
        }
        check(write(ancestry[1], &orphan, sizeof(orphan)) == sizeof(orphan),
              "publish orphan identity");
        _exit(0);
    }
    pid_t orphan;
    check(read(ancestry[0], &orphan, sizeof(orphan)) == sizeof(orphan), "read orphan identity");
    reap(parent);
    const auto replacement = fork();
    check(replacement >= 0, "old parent identity reuse");
    if (!replacement) {
        byte(replacement_gate[0], false);
        _exit(0);
    }
    check(replacement == parent, "old parent PID recycled");
    byte(orphan_gate[1], true);
    reap(orphan); // This test runs in PID 1, now the orphan's actual parent.
    byte(replacement_gate[1], true);
    reap(replacement);
    close(ancestry[0]);
    close(ancestry[1]);
    close(orphan_gate[0]);
    close(orphan_gate[1]);
    close(replacement_gate[0]);
    close(replacement_gate[1]);
    const char message[] = "userspace: sparse identities/40 processes/group lifetime/undo passed\n";
    write(1, message, sizeof(message) - 1);
}
#endif
