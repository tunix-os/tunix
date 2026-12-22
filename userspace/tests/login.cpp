// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <tunix/login.h>
#include <tunix/workload.h>
#include <tunix.h>
#include <pty.h>
#include <unistd.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <poll.h>
#include <tunix/ipc.h>

#if TUNIX_SELF_TESTS
namespace {
void check(bool value, const char* reason) {
    if (!value) {
        dprintf(2, "login: FAIL %s errno=%d\n", reason, errno);
        _exit(96);
    }
}

tunix_login_identity request() {
    tunix_login_identity value{};
    value.version = TUNIX_LOGIN_VERSION;
    value.size = sizeof(value);
    return value;
}

struct tunix_workload_sample workload_row(pid_t pid) {
    struct tunix_workload_sample result{};
    result.version = TUNIX_WORKLOAD_VERSION;
    result.size = sizeof(result);
    result.pid = pid;
    return result;
}

void login_workloads() {
    int prepared[2], release[2];
    check(!pipe(prepared) && !pipe(release), "login workload fixtures");
    pid_t children[3]{};
    for (unsigned i = 0; i < 3; ++i) {
        children[i] = fork();
        check(children[i] >= 0, "start concurrent login");
        if (!children[i]) {
            close(prepared[0]);
            close(release[1]);
            int master, slave;
            check(setsid() == getpid() && !openpty(&master, &slave, nullptr, nullptr, nullptr) &&
                      !ioctl(slave, TU_TIOCSCTTY, 0),
                  "distinct login PTY");
            auto record = request();
            record.uid = i == 2 ? 1001 : 1000;
            strcpy(record.name, i == 2 ? "bob" : "alice");
            check(!tunix_login_control(TU_LOGIN_SET, &record) && !setuid(record.uid),
                  "workload follows authenticated account");
            auto row = workload_row(0);
            check(!tunix_workload_sample(&row) && row.kind == TU_WORKLOAD_LOGIN &&
                      row.uid == record.uid && row.members == 1,
                  "unprivileged own workload query");
            if (i == 2) {
                row = workload_row(children[0]);
                check(tunix_workload_sample(&row) == -1 && errno == EPERM,
                      "other UID cannot read workload usage");
            }
            char byte;
            check(write(prepared[1], "r", 1) == 1 && read(release[0], &byte, 1) == 1,
                  "keep login workload visible");
            // Keep the controlling master open until exit to avoid a live SIGHUP.
            _exit(0);
        }
    }
    close(prepared[1]);
    close(release[0]);
    for (unsigned i = 0; i < 3; ++i) {
        char byte;
        check(read(prepared[0], &byte, 1) == 1, "concurrent login readiness");
    }
    struct tunix_workload_sample rows[3]{};
    for (unsigned i = 0; i < 3; ++i) {
        rows[i] = workload_row(children[i]);
        check(!tunix_workload_sample(&rows[i]) && rows[i].kind == TU_WORKLOAD_LOGIN,
              "administrator can inspect login workload");
    }
    check(rows[0].identity != rows[1].identity && rows[0].parent == rows[1].parent &&
              rows[0].parent != rows[2].parent,
          "independent logins share only their account parent");
    check(write(release[1], "rrr", 3) == 3, "release concurrent logins");
    close(release[1]);
    close(prepared[0]);
    for (auto child : children) {
        int status;
        check(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status),
              "collect concurrent login");
    }
    puts("userspace: independent login workloads and observation authority passed");
}
}
#endif

extern "C" void login_identity_tests() {
#if TUNIX_SELF_TESTS
    auto value = request();
    check(tunix_login_control(TU_LOGIN_GET, &value) == -1 && errno == ENXIO,
          "init has no fabricated login");
    value.uid = 1000;
    strcpy(value.name, "alice");
    check(tunix_login_control(TU_LOGIN_SET, &value) == -1 && errno == EPERM,
          "signed init is not a login worker");
    const auto child = fork();
    check(child >= 0, "identity fork");
    if (!child) {
        value = request();
        value.uid = 1000;
        strcpy(value.name, "alice");
        check(tunix_login_control(TU_LOGIN_SET, &value) == -1 && errno == ENOTTY,
              "requires controlling session");
        int master, slave;
        check(setsid() == getpid() && !openpty(&master, &slave, nullptr, nullptr, nullptr) &&
                  !ioctl(slave, TU_TIOCSCTTY, 0),
              "private login terminal");
        check(tunix_login_control(TU_LOGIN_SET, reinterpret_cast<tunix_login_identity*>(1)) == -1 &&
                  errno == EFAULT,
              "failed setup copy has no effects");
        value.name[6] = 'X';
        check(tunix_login_control(TU_LOGIN_SET, &value) == -1 && errno == EINVAL,
              "canonical zero padding");
        value.name[6] = 0;
        check(!tunix_login_control(TU_LOGIN_SET, &value), "publish login once");
        value = request();
        check(!tunix_login_control(TU_LOGIN_GET, &value) && value.identity && value.uid == 1000 &&
                  value.terminal && value.generation && !strcmp(value.name, "alice"),
              "stable identity snapshot");
        auto again = request();
        again.uid = 0;
        strcpy(again.name, "root");
        check(tunix_login_control(TU_LOGIN_SET, &again) == -1 && errno == EPERM,
              "cannot relabel a login");
        char name[33] = "unchanged";
        check(getlogin_r(name, 2) == ERANGE && !strcmp(name, "unchanged"),
              "short name does not publish");
        check(!getlogin_r(name, sizeof(name)) && !strcmp(name, "alice"), "POSIX login name");
        const int scope = tunix_service_scope(O_CLOEXEC);
        const int listener =
            scope >= 0 ? tunix_service_listen(scope, "login-test", SOCK_SEQPACKET, 1) : -1;
        check(listener >= 0, "private identity listener");
        const auto inherited = fork();
        check(inherited >= 0, "inherited identity fork");
        if (!inherited) {
            auto copy = request();
            check(!tunix_login_control(TU_LOGIN_GET, &copy) && copy.identity == value.identity,
                  "fork retains exact login");
            check(!setgroups(0, nullptr) && !setgid(1000) && !setuid(1000), "credential drop");
            check(!strcmp(getlogin(), "alice"), "credential drop retains login name");
            close(listener);
            const int connection = tunix_service_connect(scope, "login-test", SOCK_CLOEXEC);
            check(connection >= 0, "unprivileged scoped connection");
            tunix_login_peer peer{};
            socklen_t bytes = sizeof(peer);
            check(!getsockopt(connection, SOL_SOCKET, TUNIX_SO_LOGIN_PEER, &peer, &bytes) &&
                      bytes == sizeof(peer) && peer.version == TUNIX_LOGIN_VERSION &&
                      peer.uid == 0 && peer.login.identity == value.identity && peer.process &&
                      peer.login.uid == 1000 && peer.terminal == value.terminal,
                  "authenticated listener login snapshot");
            close(connection);
            close(scope);
            check(tunix_login_control(TU_LOGIN_SET, &again) == -1 && errno == EPERM,
                  "nonroot cannot set identity");
            char path[] = "/bin/child", option[] = "login-identity";
            char* arguments[]{path, option, nullptr};
            execve(path, arguments, nullptr);
            check(false, "login exec");
        }
        const int accepted = tunix_service_accept(listener, SOCK_CLOEXEC);
        check(accepted >= 0, "accept authenticated login peer");
        tunix_login_peer peer{};
        socklen_t bytes = sizeof(peer);
        check(!getsockopt(accepted, SOL_SOCKET, TUNIX_SO_LOGIN_PEER, &peer, &bytes) &&
                  bytes == sizeof(peer) && peer.pid == inherited && peer.uid == 1000 &&
                  peer.real_uid == 1000 && peer.process != value.identity &&
                  peer.login.identity == value.identity && peer.terminal == value.terminal,
              "kernel-stamped connecting credentials and inherited login");
        close(accepted);
        close(listener);
        close(scope);
        int status;
        check(waitpid(inherited, &status, 0) == inherited && WIFEXITED(status) &&
                  !WEXITSTATUS(status),
              "fork/exec identity collection");
        // This process is also the foreground session leader. Closing its own
        // master here races SIGHUP from the PTY retirement worker against exit.
        // Leave the pair to process teardown. The PTY suite tests live hangups.
        _exit(0);
    }
    int status;
    check(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status),
          "login collection");
    // A separate session may retain an ordinary physical description. Logout
    // must revoke that description too, without retiring init's boot sinks.
    const int retained = open("/dev/tty0", O_RDWR | O_NOCTTY | O_NONBLOCK);
    check(retained >= 0, "foreign-session physical description");
    const auto physical = fork();
    check(physical >= 0, "physical ownership fork");
    if (!physical) {
        check(setsid() == getpid() && !ioctl(0, TU_TIOCSCTTY, 0), "physical login session");
        auto identity = request();
        identity.uid = 1000;
        strcpy(identity.name, "alice");
        check(!tunix_login_control(TU_LOGIN_SET, &identity), "physical login identity");
        identity = request();
        check(!tunix_login_control(TU_LOGIN_GET, &identity), "physical endpoint generation");
        tunix_login_terminal owner{TUNIX_LOGIN_VERSION, sizeof(owner),          1000, 1000, 0600, 0,
                                   identity.terminal,   identity.generation + 1};
        check(ioctl(0, TUNIX_TTY_SET_OWNER, &owner) == -1 && errno == ESTALE,
              "stale ownership handoff rejected");
        --owner.generation;
        check(!ioctl(0, TUNIX_TTY_SET_OWNER, &owner), "publish physical node owner");
        struct stat status{};
        check(!fstat(0, &status) && status.st_uid == 1000 && status.st_gid == 1000 &&
                  (status.st_mode & 0777) == 0600,
              "coherent physical devfs metadata");
        owner.uid = owner.gid = 0;
        check(!ioctl(0, TUNIX_TTY_SET_OWNER, &owner), "restore supervisor ownership");
        check(!setuid(1000), "physical nonroot principal");
        check(ioctl(0, TUNIX_TTY_SET_OWNER, &owner) == -1 && errno == EPERM,
              "nonroot cannot assign terminal ownership");
        _exit(0);
    }
    check(waitpid(physical, &status, 0) == physical && WIFEXITED(status) && !WEXITSTATUS(status),
          "physical ownership retirement");
    char byte = 0;
    check(read(retained, &byte, 1) == 0, "retired foreign read is EOF");
    check(write(retained, "x", 1) == -1 && errno == EIO, "retired foreign write is EIO");
    check(tcgetsid(retained) == -1 && errno == EIO, "retired foreign control rejected");
    pollfd ready{retained, POLLIN | POLLOUT, 0};
    check(poll(&ready, 1, 0) == 1 && (ready.revents & POLLHUP), "retired foreign poll hangs up");
    struct stat metadata{};
    check(!stat("/dev/tty0", &metadata) && !metadata.st_uid && !metadata.st_gid &&
              (metadata.st_mode & 0777) == 0600,
          "logout restores root-owned physical node");
    close(retained);
    login_workloads();
    puts("userspace: stable login identity, credential separation and fork/exec passed");
#endif
}
