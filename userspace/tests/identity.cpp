// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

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
    // A session outlives its leader and its leader's original process group.
    // The surviving group must reserve the SID against ordinary PID reuse.
    const auto original_session = getsid(0);
    check(original_session > 0 && getsid(getpid()) == original_session, "initial session");
    check(setsid() == -1 && errno == EPERM, "group leader cannot create session");
    int session_info[2], session_exit[2], survivor_exit[2];
    check(!pipe(session_info) && !pipe(session_exit) && !pipe(survivor_exit), "session pipes");
    const auto session_leader = fork();
    check(session_leader >= 0, "session leader fork");
    if (!session_leader) {
        check(getsid(0) == original_session, "fork inherits session");
        check(setsid() == getpid() && getsid(0) == getpid() && getpgrp() == getpid(),
              "setsid establishes session and group");
        check(setpgid(0, 0) == -1 && errno == EPERM, "session leader group is fixed");
        const auto survivor = fork();
        check(survivor >= 0, "session survivor fork");
        if (!survivor) {
            byte(survivor_exit[0], false);
            check(getsid(0) != original_session && getsid(0) != getpid(), "leaderless session");
            _exit(0);
        }
        check(!setpgid(survivor, survivor), "separate group in session");
        check(write(session_info[1], &survivor, sizeof(survivor)) == sizeof(survivor),
              "publish session survivor");
        byte(session_exit[0], false);
        _exit(0);
    }
    pid_t survivor;
    check(read(session_info[0], &survivor, sizeof(survivor)) == sizeof(survivor), "session ready");
    check(getsid(session_leader) == session_leader && getsid(survivor) == session_leader,
          "query another session");
    check(setpgid(session_leader, 0) == -1 && errno == EPERM, "cross-session child refusal");
    const auto outsider = fork();
    check(outsider >= 0, "outsider fork");
    if (!outsider) {
        check(setpgid(0, survivor) == -1 && errno == EPERM, "cross-session group refusal");
        _exit(0);
    }
    reap(outsider);
    byte(session_exit[1], true);
    reap(session_leader);
    check(getsid(survivor) == session_leader, "SID retained after leader reap");
    for (unsigned i = 0; i != 8; ++i) {
        const auto churn = fork();
        check(churn >= 0, "session identity churn");
        if (!churn)
            _exit(0);
        check(churn != session_leader, "live session reserves identity");
        reap(churn);
    }
    byte(survivor_exit[1], true);
    reap(survivor);
    const auto reused_sid = fork();
    check(reused_sid >= 0, "released session fork");
    if (!reused_sid)
        _exit(0);
    check(reused_sid == session_leader, "last group releases SID identity");
    reap(reused_sid);
    close(session_info[0]);
    close(session_info[1]);
    close(session_exit[0]);
    close(session_exit[1]);
    close(survivor_exit[0]);
    close(survivor_exit[1]);
    // SIGCONT has a session exception; other signals retain credential checks.
    int target_ready[2], target_release[2];
    check(!pipe(target_ready) && !pipe(target_release), "signal session pipes");
    const auto target = fork();
    check(target >= 0, "signal target fork");
    if (!target) {
        check(!setpgid(0, 0) && !setgid(1100) && !setuid(1100), "target credentials");
        byte(target_ready[1], true);
        byte(target_release[0], false);
        _exit(0);
    }
    byte(target_ready[0], false);
    for (unsigned separate = 0; separate < 2; ++separate) {
        const auto sender = fork();
        check(sender >= 0, "signal sender fork");
        if (!sender) {
            if (separate)
                check(setsid() == getpid(), "sender separate session");
            check(!setgid(1101) && !setuid(1101), "sender credentials");
            check(kill(target, SIGINT) == -1 && errno == EPERM, "normal signal permission");
            if (separate) {
                check(kill(target, SIGCONT) == -1 && errno == EPERM,
                      "cross-session continue refusal");
                check(kill(-target, SIGCONT) == -1 && errno == EPERM,
                      "cross-session group refusal");
            } else {
                check(!kill(target, SIGCONT), "same-session continue exception");
                check(!kill(-target, SIGCONT), "same-session group continue exception");
            }
            _exit(0);
        }
        reap(sender);
    }
    byte(target_release[1], true);
    reap(target);
    close(target_ready[0]);
    close(target_ready[1]);
    close(target_release[0]);
    close(target_release[1]);
    const char session_message[] =
        "userspace: sessions/inheritance/group isolation/SID lifetime passed\n";
    write(1, session_message, sizeof(session_message) - 1);
    const char message[] = "userspace: sparse identities/40 processes/group lifetime/undo passed\n";
    write(1, message, sizeof(message) - 1);
}
#endif
