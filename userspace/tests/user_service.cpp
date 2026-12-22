// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "../services/user/client.hpp"
#include "../services/supervisor.hpp"
#include <tunix/service.h>
#include <tunix/ipc.h>
#include <sys/socket.h>
#include <tunix/login.h>
#include <tunix/capability.h>
#include <tunix.h>
#include <pty.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#if TUNIX_USER_TEST
namespace {
using service::users::Client;

void check(bool value, const char* reason) {
    if (!value) {
        dprintf(2, "user-service: FAIL %s errno=%d\n", reason, errno);
        _exit(96);
    }
}

#include "discovery_pressure.hpp"

tunix_user_reply call(Client& client, unsigned operation, const char* name = "",
                      uint64_t revision = 0) {
    tunix_user_request request{};
    request.operation = operation;
    request.revision = revision;
    strcpy(request.name, name);
    tunix_user_reply reply{};
    check(!client.call(request, reply), "control transport");
    return reply;
}

void tool(int scope, const char* path, const char* first, const char* second = nullptr,
          const char* third = nullptr, const char* fourth = nullptr) {
    const auto child = fork();
    check(child >= 0, "account tool fork");
    if (!child) {
        const int retained = fcntl(scope, F_DUPFD, 32);
        check(retained >= 0, "tool connection scope");
        char environment[48];
        snprintf(environment, sizeof(environment), "TUNIX_USER_FD=%d", retained);
        char* arguments[]{const_cast<char*>(path),   const_cast<char*>(first),
                          const_cast<char*>(second), const_cast<char*>(third),
                          const_cast<char*>(fourth), nullptr};
        char* variables[]{environment, nullptr};
        execve(path, arguments, variables);
        _exit(95);
    }
    int result;
    check(waitpid(child, &result, 0) == child && WIFEXITED(result) && !WEXITSTATUS(result),
          "native account tool status");
}

}
#endif

extern "C" void user_service_tests() {
#if TUNIX_USER_TEST
    const int config = open("/etc/user-srv.conf", O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, 0600);
    check(config >= 0, "account configuration for growable workers");
    char comment[1024];
    memset(comment, 'x', sizeof(comment));
    comment[0] = '#';
    comment[sizeof(comment) - 1] = '\n';
    for (unsigned i = 0; i < 5; ++i)
        check(write(config, comment, sizeof(comment)) == sizeof(comment), "large account config");
    constexpr char worker_config[] = "workers=8\n";
    check(write(config, worker_config, sizeof(worker_config) - 1) == sizeof(worker_config) - 1 &&
              !close(config),
          "eight worker settings");
    service::Supervisor users(TU_ROLE_USER);
    check(!users.start(10000), "controlled root account provider");
    {
        Client conversations[64];
        for (auto& connection : conversations)
            check(!connection.connect(users.scope()), "retain 64 account conversations");
        for (unsigned pass = 0; pass < 2; ++pass)
            for (auto& connection : conversations)
                check(!call(connection, TU_USER_STATUS).error,
                      "reuse retained account conversation");
        puts("user-service: 64 live conversations and eight configured workers passed");
    }
    Client client;
    check(!client.connect(users.scope()), "attested account provider");
    auto status = call(client, TU_USER_STATUS);
    check(!status.error && !status.flags && status.revision, "canonical store ready");
    // Exercise the shipped clients before the first ordinary account. Neither
    // system IDs nor a separately selected primary group consume login IDs.
    tool(users.scope(), "/usr/sbin/groupadd", "--system", "spool");
    tool(users.scope(), "/usr/sbin/useradd", "-r", "-g", "spool", "spooler");
    tool(users.scope(), "/usr/sbin/useradd", "--system", "worker");
    const auto spool = call(client, TU_GROUP_LOOKUP, "spool");
    const auto daemon = call(client, TU_USER_LOOKUP, "spooler");
    const auto worker_account = call(client, TU_USER_LOOKUP, "worker");
    const auto team = call(client, TU_GROUP_LOOKUP, "worker");
    check(!spool.error && !daemon.error && !worker_account.error && !team.error &&
              spool.gid == 999 && daemon.uid == 999 && daemon.gid == spool.gid &&
              worker_account.uid == 998 && worker_account.gid == team.gid && team.gid == 998 &&
              !strcmp(worker_account.home, "/nonexistent") &&
              !strcmp(worker_account.shell, "/usr/sbin/nologin") && access("/home/worker", F_OK) &&
              errno == ENOENT,
          "locked system allocation with explicit and private groups");
    status = call(client, TU_USER_STATUS);
    check(!status.error, "revision after system account creation");
    auto group = call(client, TU_GROUP_LOOKUP, "staff");
    if (group.error == ENOENT) {
        auto added = call(client, TU_GROUP_ADD, "staff", status.revision);
        check(!added.error, "create group");
        status = added;
        group = call(client, TU_GROUP_LOOKUP, "staff");
    }
    check(!group.error && group.gid == 1000, "persistent canonical group");
    auto account = call(client, TU_USER_LOOKUP, "alice");
    if (account.error == ENOENT) {
        tunix_user_request request{};
        request.operation = TU_USER_ADD;
        request.revision = status.revision;
        request.gid = group.gid;
        strcpy(request.name, "alice");
        strcpy(request.home, "/home/alice");
        strcpy(request.shell, "/bin/sh");
        tunix_user_reply added{};
        check(!client.call(request, added) && !added.error, "create locked account");
        status = added;
        request = {};
        request.operation = TU_USER_PASSWORD;
        request.revision = status.revision;
        strcpy(request.name, "alice");
        strcpy(request.new_password, "disposable-test-phrase");
        check(!client.call(request, added) && !added.error,
              "set password without argv/log exposure");
        status = added;
        account = call(client, TU_USER_LOOKUP, "alice");
    }
    check(!account.error && account.uid == 1000 && account.gid == 1000 && account.group_count == 1,
          "persistent canonical account");
    auto stale = call(client, TU_USER_DELETE, "alice", status.revision + 1);
    check(stale.error == ESTALE && !call(client, TU_USER_LOOKUP, "alice").error,
          "stale mutation has no effects");
    constexpr unsigned added_groups = 20;
    for (unsigned i = 0; i < added_groups; ++i) {
        char name[33];
        snprintf(name, sizeof(name), "scale%u", i);
        auto created = call(client, TU_GROUP_ADD, name, status.revision);
        check(!created.error, "create group above legacy vector capacity");
        tunix_user_request membership{};
        membership.operation = TU_GROUP_MEMBER;
        membership.flags = TU_USER_EDIT_ADD_MEMBER;
        membership.revision = created.revision;
        strcpy(membership.name, "alice");
        strcpy(membership.replacement, name);
        check(!client.call(membership, status) && !status.error, "add extended membership");
    }
    check(!mkdir("/etc/skel/.config", 0755), "skeleton directory");
    const int skeleton = open("/etc/skel/.config/welcome", O_WRONLY | O_CREAT | O_EXCL, 0644);
    check(skeleton >= 0 && write(skeleton, "welcome\n", 8) == 8 && !close(skeleton) &&
              !symlink(".config/welcome", "/etc/skel/welcome"),
          "skeleton file and literal symlink");
    const int firstboot = open("/etc/tunix-users/firstboot", O_WRONLY | O_CREAT | O_EXCL, 0600);
    check(firstboot >= 0 && write(firstboot, "setup\n", 6) == 6 && !fsync(firstboot) &&
              !close(firstboot),
          "explicit provisioning marker");
    // Image provisioning precedes provider startup. Restart on this newly
    // provisioned store just as init would on its first boot.
    client.close();
    check(!users.stop() && !users.start(10000) && !client.connect(users.scope()),
          "load provisioned store on startup");
    auto setup_status = call(client, TU_USER_STATUS);
    check(!setup_status.error && (setup_status.flags & TU_USER_NEEDS_SETUP), "first-boot status");
    client.close();
    // A privileged worker owns prompting/session setup; the password service
    // itself never forks a process carrying its verifier/database heap.
    const auto worker = fork();
    check(worker >= 0, "login worker fork");
    if (!worker) {
        int master, slave;
        check(setsid() == getpid() && !openpty(&master, &slave, nullptr, nullptr, nullptr) &&
                  !ioctl(slave, TU_TIOCSCTTY, 0),
              "worker controlling terminal");
        Client auth;
        check(!auth.connect(users.scope()), "worker private conversation");
        tunix_user_request request{};
        request.operation = TU_USER_SETUP;
        request.revision = setup_status.revision;
        strcpy(request.name, "firstadmin");
        strcpy(request.password, "disposable-setup-phrase");
        strcpy(request.new_password, "disposable-setup-phrase");
        tunix_user_reply setup{};
        const int setup_transport = auth.call(request, setup);
        if (setup_transport || setup.error)
            dprintf(2, "user-service: setup transport=%d error=%d revision=%llu flags=%u\n",
                    setup_transport, setup.error, (unsigned long long)setup.revision, setup.flags);
        check(!setup_transport && !setup.error, "first-boot administrator transaction");
        auto administrator = call(auth, TU_USER_LOOKUP, "firstadmin");
        const auto admin = call(auth, TU_GROUP_LOOKUP, "admin");
        check(!administrator.error && administrator.uid == 1001 && administrator.gid >= 1000 &&
                  administrator.group_count == 2 && !admin.error && admin.gid >= 100 &&
                  admin.gid < 1000 && administrator.groups[1] == admin.gid,
              "regular admin and supplementary policy group");
        struct stat home{};
        check(!stat("/home/firstadmin", &home) && home.st_uid == 1001 &&
                  (home.st_mode & 0777) == 0700,
              "private home ownership after commit");
        check(!stat("/home/firstadmin/.config/welcome", &home) && home.st_uid == 1001 &&
                  home.st_size == 8,
              "skeleton bytes and nested ownership");
        char link[64]{};
        check(readlink("/home/firstadmin/welcome", link, sizeof(link)) == 15 &&
                  !memcmp(link, ".config/welcome", 15),
              "skeleton link remains literal");
        check(!(call(auth, TU_USER_STATUS).flags & TU_USER_NEEDS_SETUP), "setup marker retired");
        explicit_bzero(&request, sizeof(request));
        request.operation = TU_USER_AUTHENTICATE;
        request.purpose = TU_USER_LOGIN;
        request.flags = TU_USER_EXTENDED_GROUPS;
        strcpy(request.name, "alice");
        strcpy(request.password, "wrong");
        tunix_user_reply reply{};
        int group_fd = -1;
        check(!auth.call(request, reply, 30000, -1, &group_fd) && group_fd < 0 &&
                  reply.error == EACCES && !reply.uid && !reply.group_count,
              "wrong password exposes no credential result");
        memset(request.password, 0, sizeof(request.password));
        strcpy(request.password, "disposable-test-phrase");
        check(!auth.call(request, reply, 30000, -1, &group_fd) && !reply.error &&
                  reply.uid == 1000 && reply.gid == 1000 && reply.group_count == added_groups + 1 &&
                  group_fd >= 0 && !close(group_fd),
              "canonical authenticated credentials");
        explicit_bzero(&request, sizeof(request));
        tunix_login_identity identity{};
        identity.version = TUNIX_LOGIN_VERSION;
        identity.size = sizeof(identity);
        identity.uid = reply.uid;
        strcpy(identity.name, reply.name);
        check(!tunix_login_control(TU_LOGIN_SET, &identity), "worker establishes login");
        identity = {};
        identity.version = TUNIX_LOGIN_VERSION;
        identity.size = sizeof(identity);
        check(!tunix_login_control(TU_LOGIN_GET, &identity), "registered login identity");
        tunix_user_request registration{};
        registration.operation = TU_USER_SESSION_OPEN;
        registration.flags = TU_USER_EXTENDED_GROUPS;
        registration.revision = reply.revision;
        registration.session_record = {identity.identity,
                                       identity.terminal,
                                       identity.generation,
                                       0,
                                       getpid(),
                                       reply.uid,
                                       {},
                                       {},
                                       {}};
        strcpy(registration.session_record.name, reply.name);
        strcpy(registration.session_record.terminal_name, "pty-test");
        tunix_user_reply admitted{};
        check(!auth.call(registration, admitted, 30000, -1, &group_fd) && !admitted.error &&
                  admitted.session == identity.identity &&
                  admitted.group_count == added_groups + 1 && group_fd >= 0,
              "final attempt-bound admission and session roster");
        const auto bytes = (size_t(admitted.group_count) * sizeof(gid_t) + 4095) & ~size_t(4095);
        auto* gids =
            static_cast<const gid_t*>(mmap(nullptr, bytes, PROT_READ, MAP_SHARED, group_fd, 0));
        check(gids != MAP_FAILED && !close(group_fd) && gids[0] == 1000,
              "read the complete sealed session group vector");
        auth.close();
        check(!tunix_device_rights_limit(0) && !setgroups(admitted.group_count, gids) &&
                  !munmap(const_cast<gid_t*>(gids), bytes) && !setgid(reply.gid) &&
                  !setuid(reply.uid),
              "drop all credential sets");
        check(getgroups(0, nullptr) == int(added_groups + 1), "extended groups survive UID drop");
        check(open("/etc/shadow", O_RDONLY) == -1 && errno == EACCES &&
                  open("/etc/tunix-users/accounts", O_RDONLY) == -1 && errno == EACCES,
              "nonroot cannot read password verifiers");
        check(open("/home/firstadmin/.config/welcome", O_RDONLY) == -1 && errno == EACCES,
              "another account's private home is inaccessible");
        Client ordinary;
        check(!ordinary.connect(users.scope()), "ordinary account connection");
        auto denied = call(ordinary, TU_GROUP_ADD, "forbidden", reply.revision);
        check(denied.error == EPERM, "nonroot cannot administer accounts");
        tunix_user_request system{};
        system.operation = TU_GROUP_ADD;
        system.flags = TU_USER_CREATE_SYSTEM;
        system.revision = reply.revision;
        strcpy(system.name, "forbidden");
        check(!ordinary.call(system, denied) && denied.error == EPERM,
              "system allocation requires the same administrator authority");
        auto uid = call(ordinary, TU_USER_LOOKUP, "alice");
        check(!uid.error && uid.uid == 1000 && !strcmp(getlogin(), "alice"),
              "ordinary metadata and login");
        tunix_user_request change{};
        change.operation = TU_USER_PASSWORD;
        change.revision = uid.revision;
        strcpy(change.name, "alice");
        strcpy(change.password, "wrong-current-phrase");
        strcpy(change.new_password, "disposable-replacement-phrase");
        tunix_user_reply changed{};
        check(!ordinary.call(change, changed) && changed.error == EACCES,
              "own password change requires current password");
        memset(change.password, 0, sizeof(change.password));
        strcpy(change.password, "disposable-test-phrase");
        check(!ordinary.call(change, changed) && !changed.error && changed.revision > uid.revision,
              "nonroot own password change");
        explicit_bzero(&change, sizeof(change));
        ordinary.close();
        close(slave);
        close(master);
        _exit(0);
    }
    int result;
    check(waitpid(worker, &result, 0) == worker && WIFEXITED(result) && !WEXITSTATUS(result),
          "worker credential/isolation checks");
    check(!client.connect(users.scope()), "supervisor roster connection");
    auto session = call(client, TU_USER_SESSION_NEXT);
    check(!session.error && session.session_record.identity &&
              session.session_record.pid == worker && session.session_record.uid == 1000 &&
              !strcmp(session.session_record.name, "alice"),
          "login roster independent of current credentials");
    tunix_user_request retirement{};
    retirement.operation = TU_USER_SESSION_CLOSE;
    retirement.session_record.identity = session.session_record.identity;
    tunix_user_reply retired{};
    check(!client.call(retirement, retired) && !retired.error,
          "exact supervisor session retirement");
    check(!client.call(retirement, retired) && retired.error == ENOENT,
          "retirement retry after lost acknowledgement converges");
    check(!call(client, TU_USER_SESSION_NEXT).session_record.identity, "retired roster empty");
    // Replay a retained supervisor record twice per incarnation. Reusing the
    // PID must not let a delayed close remove the next occupant of the VT.
    tunix_user_request restore{};
    restore.operation = TU_USER_SESSION_RESTORE;
    restore.session_record = session.session_record;
    for (unsigned i = 0; i < 130; ++i) {
        ++restore.session_record.identity;
        ++restore.session_record.generation;
        check(!client.call(restore, retired) && !retired.error && !client.call(restore, retired) &&
                  !retired.error,
              "retry restored admission after lost reply");
        check(!client.call(retirement, retired) && retired.error == ENOENT,
              "delayed close cannot retire reused PID");
        const auto current = call(client, TU_USER_SESSION_NEXT);
        check(current.session_record.identity == restore.session_record.identity &&
                  current.session_record.started_ns == session.session_record.started_ns,
              "restore preserved exact public record");
        retirement.session_record.identity = restore.session_record.identity;
        check(!client.call(retirement, retired) && !retired.error, "release roster capacity");
    }
    {
        constexpr unsigned retained_count = 192;
        const auto base = restore.session_record.identity;
        for (unsigned n = retained_count; n; --n) {
            restore.session_record.identity = base + n;
            check(!client.call(restore, retired) && !retired.error, "grow live login roster");
        }
        tunix_user_request next{};
        next.operation = TU_USER_SESSION_NEXT;
        for (unsigned n = 1; n <= retained_count; ++n) {
            check(!client.call(next, retired) && !retired.error &&
                      retired.session_record.identity == base + n,
                  "ordered login roster pagination");
            next.session_record.identity = base + n;
            retirement.session_record.identity = base + n;
            check(!client.call(retirement, retired) && !retired.error, "retire grown roster entry");
        }
        check(!client.call(next, retired) && !retired.session_record.identity, "roster end");
        puts("user-service: 192 live login roster entries and retirement passed");
    }
    client.close();
    {
        // Four distinct UIDs also fill the global 16-scope/64-listener pool.
        DiscoveryPressure accounts(0), disks(8), extra_a(20), extra_b(21);
        check(!users.stop() && !users.start(10000), "account restart under quota pressure");
        service::Supervisor storage(TU_ROLE_STORAGE);
        check(!storage.start(10000, users.scope()) && !storage.stop() &&
                  !storage.start(10000, users.scope()) && !storage.stop(),
              "storage publication and replacement under quota pressure");
    }
    // Refill after the holders exited to check exact recovery on final close.
    {
        DiscoveryPressure recovered(0);
    }
    check(!client.connect(users.scope()), "fresh provider enrollment");
    account = call(client, TU_USER_LOOKUP, "alice");
    check(!account.error && account.uid == 1000, "canonical accounts survive restart");
    const auto restored = call(client, TU_USER_LOOKUP, "worker");
    check(!restored.error && restored.uid == worker_account.uid &&
              restored.gid == worker_account.gid,
          "system UID and GID survive restart");
    puts("user-service: core, system, first admin and login ID ranges passed");
    client.close();
    // An ordinary account sharing the policy group's name must not acquire
    // administration through primary membership.
    tool(users.scope(), "/usr/sbin/useradd", "admin");
    check(!client.connect(users.scope()), "private admin name lookup");
    const auto named_admin = call(client, TU_USER_LOOKUP, "admin");
    const auto policy_group = call(client, TU_GROUP_LOOKUP, "admin");
    check(!named_admin.error && !policy_group.error && named_admin.uid >= 1000 &&
              named_admin.gid >= 1000 && named_admin.gid != policy_group.gid &&
              named_admin.group_count == 1,
          "a login name alone does not grant admin");
    client.close();
    tool(users.scope(), "/usr/sbin/userdel", "admin");
    tool(users.scope(), "/usr/sbin/groupdel", "admin-login");
    tool(users.scope(), "/usr/sbin/groupadd", "toolgroup");
    char wide[128] = "/etc/skel";
    for (unsigned depth = 0; depth < 12; ++depth) {
        strcat(wide, "/d");
        check(!mkdir(wide, 0755), "wide skeleton depth");
    }
    for (unsigned i = 0; i < 270; ++i) {
        char path[160];
        snprintf(path, sizeof(path), "%s/%u", wide, i);
        const int entry = open(path, O_WRONLY | O_CREAT | O_EXCL, 0644);
        check(entry >= 0 && !close(entry), "wide skeleton entry");
    }
    char bulk_path[160];
    snprintf(bulk_path, sizeof(bulk_path), "%s/bulk", wide);
    constexpr off_t extent = 5 * 1024 * 1024;
    const int bulk = open(bulk_path, O_WRONLY | O_CREAT | O_EXCL, 0644);
    check(bulk >= 0 && !ftruncate(bulk, extent) && pwrite(bulk, "Z", 1, extent - 1) == 1 &&
              !close(bulk),
          "wide skeleton byte extent");
    tool(users.scope(), "/usr/sbin/useradd", "-m", "tooluser");
    tool(users.scope(), "/usr/sbin/usermod", "-c", "Tool User", "tooluser");
    tool(users.scope(), "/usr/bin/userctl", "member", "toolgroup", "tooluser", "add");
    check(!client.connect(users.scope()), "tool result query");
    auto created = call(client, TU_USER_LOOKUP, "tooluser");
    struct stat home{};
    check(!created.error && created.uid > 1001 && created.gid > 1001 && created.group_count == 2 &&
              !stat("/home/tooluser", &home) && home.st_uid == created.uid &&
              (home.st_mode & 0777) == 0700,
          "native useradd private group and prepared home");
    snprintf(bulk_path, sizeof(bulk_path), "/home/tooluser%s/bulk", wide + sizeof("/etc/skel") - 1);
    const int copied = open(bulk_path, O_RDONLY);
    char last = 0;
    check(copied >= 0 && !fstat(copied, &home) && home.st_size == extent &&
              home.st_uid == created.uid && pread(copied, &last, 1, extent - 1) == 1 &&
              last == 'Z' && !close(copied),
          "wide skeleton contents and ownership");
    puts("user-service: wide and deep home skeleton passed");
    client.close();
    tool(users.scope(), "/usr/sbin/userdel", "tooluser");
    tool(users.scope(), "/usr/sbin/groupdel", "tooluser");
    tool(users.scope(), "/usr/sbin/groupdel", "toolgroup");
    check(!users.stop(), "account provider retirement");
    // Retired directories still pin their exact incarnations. Keep several
    // live while admitting a fresh provider with its own directory.
    service::Supervisor fresh(TU_ROLE_USER);
    {
        service::Supervisor retained(TU_ROLE_USER);
        service::Supervisor another(TU_ROLE_USER);
        check(!retained.start(10000) && !retained.stop(), "pin second user scope");
        check(!another.start(10000) && !another.stop(), "pin third user scope");
        check(!fresh.start(10000), "admit user provider with three retained scopes");
        Client stale;
        check(stale.connect(retained.scope(), 100) == -1 &&
                  stale.connect(another.scope(), 100) == -1,
              "old directories cannot access the live provider");
    }
    Client old;
    check(old.connect(users.scope(), 100) == -1,
          "retired directory cannot connect to independent provider");
    check(!fresh.stop(), "release independent provider");
    puts("user-service: native accounts, credentials, authentication, rights and restart passed");
#endif
}
