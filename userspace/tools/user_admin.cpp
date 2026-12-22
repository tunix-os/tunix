// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "../services/user/client.hpp"
#include "../services/user/prompt.hpp"
#include <tunix.h>
#include <tunix/group_edit.h>
#include <tunix/ipc.h>
#include <getopt.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <errno.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

namespace {
using service::users::Client;

bool text(char* target, size_t bytes, const char* source) {
    if (!source || strlen(source) >= bytes)
        return false;
    strcpy(target, source);
    return true;
}

int invoke(Client& client, tunix_user_request& request, tunix_user_reply& reply, int fd = -1) {
    if (client.call(request, reply, 30000, fd))
        return errno;
    if (reply.error && (reply.flags & TU_USER_DEGRADED))
        fputs("Account state may already be committed; repair/restart user-srv before retrying.\n",
              stderr);
    return reply.error;
}

int usage(const char* name) {
    fprintf(
        stderr,
        "%s: native account tools\n"
        "  userctl status | member GROUP USER add|remove\n"
        "  useradd [-r|--system] [-m|-M] [-g GROUP] [-G LIST] [-d HOME] [-s SHELL] [-c DESCRIPTION] NAME\n"
        "  usermod [-l NAME] [-g GROUP] [ [-a|-r] -G LIST ] [-d HOME] [-s SHELL] [-c DESCRIPTION] [-L|-U] USER\n"
        "  -G, --groups LIST replaces supplementary groups (comma-separated names or GIDs).\n"
        "  -a, --append adds to the list. -r, --remove removes from it (usermod only).\n"
        "  userdel USER; groupadd [-f|--force] [-r|--system] GROUP; groupmod -n NAME GROUP; groupdel GROUP\n"
        "  --gid GROUP selects the primary group. --shell, --comment and --home-dir set account fields.\n"
        "  usermod also accepts --login, --lock and --unlock. groupmod accepts --new-name.\n"
        "  passwd [USER]; who; users\n"
        "System IDs are reserved for services. Login IDs start at 1000.\n"
        "Members of admin can manage all local accounts, including root.\n",
        name);
    return 2;
}

// One sealed payload keeps membership edits in the same revision as the
// account fields. An empty replacement needs no attachment.
int submit(Client& client, tunix_user_request& request, tunix_user_reply& reply, const char* list) {
    if (!list || !*list)
        return invoke(client, request, reply);
    const size_t length = strlen(list);
    if (length > UINT32_MAX)
        return E2BIG;
    request.purpose = length;
    const size_t bytes = (length + 4095) & ~size_t(4095);
    const int fd = tunix_shm_create(bytes, O_CLOEXEC);
    if (fd < 0)
        return errno;
    auto* mapping = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    int error = 0;
    if (mapping == MAP_FAILED)
        error = errno;
    else {
        memcpy(mapping, list, length);
        if (munmap(mapping, bytes) || tunix_shm_add_seals(fd, TU_SHM_SEAL_WRITE | TU_SHM_SEAL_SEAL))
            error = errno;
        else
            error = invoke(client, request, reply, fd);
    }
    close(fd);
    return error;
}

int roster(Client& client, bool names_only) {
    uint64_t cursor = 0;
    bool first = true;
    for (;;) {
        tunix_user_request request{};
        request.operation = TU_USER_SESSION_NEXT;
        request.session_record.identity = cursor;
        tunix_user_reply reply{};
        if (const int error = invoke(client, request, reply))
            return error;
        if (!reply.session)
            break;
        const auto& record = reply.session_record;
        if (record.identity <= cursor)
            return EPROTO;
        cursor = record.identity;
        if (names_only)
            printf("%s%s", first ? "" : " ", record.name);
        else
            printf("%-16s %-12s pid=%d uid=%u\n", record.name, record.terminal_name, record.pid,
                   record.uid);
        first = false;
    }
    if (names_only)
        putchar('\n');
    return 0;
}

int authorize(Client& client, tunix_user_reply& reply) {
    if (!geteuid())
        return 0;
    if (!service::users::signals())
        return errno;
    tunix_user_request request{};
    request.operation = TU_USER_AUTHENTICATE;
    request.purpose = TU_USER_SUDO;
    strcpy(request.name, "root");
    int error = service::users::response("Administrator password: ", request.password,
                                         sizeof(request.password), true)
                    ? 0
                    : errno;
    if (!error)
        error = invoke(client, request, reply);
    explicit_bzero(&request, sizeof(request));
    return error;
}

int password(Client& client, const char* target, uint64_t revision, bool administrator) {
    if (!service::users::signals())
        return errno;
    tunix_user_request request{};
    request.operation = TU_USER_PASSWORD;
    request.revision = revision;
    if (!text(request.name, sizeof(request.name), target))
        return EINVAL;
    char confirm[TUNIX_USER_PASSWORD]{};
    bool ready = (administrator || service::users::response("Current password: ", request.password,
                                                            sizeof(request.password), true)) &&
                 service::users::response("New password: ", request.new_password,
                                          sizeof(request.new_password), true) &&
                 service::users::response("Retype password: ", confirm, sizeof(confirm), true);
    int error = ready ? 0 : errno;
    if (!error && (!request.new_password[0] || strcmp(confirm, request.new_password)))
        error = EINVAL;
    explicit_bzero(confirm, sizeof(confirm));
    tunix_user_reply reply{};
    if (!error)
        error = invoke(client, request, reply);
    explicit_bzero(&request, sizeof(request));
    if (!error)
        puts("Password updated.");
    return error;
}
}

int user_admin_main(int argc, char** argv) {
    const char* name = strrchr(argv[0], '/');
    name = name ? name + 1 : argv[0];
    if (argc == 2 && (!strcmp(argv[1], "--help") || !strcmp(argv[1], "-h"))) {
        usage(name);
        return 0;
    }
    const char* list = nullptr;
    bool force = false;
    const char* value = getenv("TUNIX_USER_FD");
    char* end = nullptr;
    const long scope = value ? strtol(value, &end, 10) : -1;
    Client client;
    const bool inherited = value && *value && end && !*end && scope >= 3 && scope <= INT32_MAX;
    int connection = inherited ? client.connect(int(scope)) : client.connect_login();
    // A nested shell can outlive the provider whose discovery snapshot it
    // received. Rediscover only before sending a single application packet.
    if (inherited && connection && (errno == ECONNREFUSED || errno == ESTALE))
        connection = client.connect_login();
    if (connection) {
        perror(name);
        return 1;
    }
    tunix_user_request request{};
    request.operation = TU_USER_STATUS;
    tunix_user_reply reply{};
    int error = invoke(client, request, reply);
    if (error)
        goto done;
    if (!strcmp(name, "who") || !strcmp(name, "users")) {
        if (argc != 1)
            return usage(name);
        error = roster(client, !strcmp(name, "users"));
        goto done;
    }
    if (!strcmp(name, "passwd")) {
        if (argc > 2)
            return usage(name);
        const passwd* account = argc == 1 ? getpwuid(getuid()) : nullptr;
        char target[33]{};
        if (!text(target, sizeof(target),
                  argc == 2 ? argv[1]
                  : account ? account->pw_name
                            : nullptr)) {
            error = account || argc == 2 ? EINVAL : ENOENT;
            goto done;
        }
        bool administrator = !geteuid();
        if (geteuid()) {
            const struct passwd* destination = getpwnam(target);
            if (destination && destination->pw_uid != getuid()) {
                error = authorize(client, reply);
                administrator = !error;
            }
        }
        if (!error)
            error = password(client, target, reply.revision, administrator);
        goto done;
    }
    request = {};
    request.revision = reply.revision;
    if (!strcmp(name, "userctl")) {
        if (argc == 2 && !strcmp(argv[1], "status")) {
            printf("revision=%llu degraded=%u setup=%u\n", (unsigned long long)reply.revision,
                   !!(reply.flags & TU_USER_DEGRADED), !!(reply.flags & TU_USER_NEEDS_SETUP));
            return 0;
        }
        if (argc != 5 || strcmp(argv[1], "member") ||
            (strcmp(argv[4], "add") && strcmp(argv[4], "remove")) ||
            !text(request.name, sizeof(request.name), argv[3]) ||
            !text(request.replacement, sizeof(request.replacement), argv[2]))
            return usage(name);
        request.operation = TU_GROUP_MEMBER;
        request.flags = !strcmp(argv[4], "add") ? TU_USER_EDIT_ADD_MEMBER : 0;
    } else if (!strcmp(name, "groupmod")) {
        static const option options[] = {{"new-name", required_argument, nullptr, 'n'}, {}};
        if (getopt_long(argc, argv, "n:", options, nullptr) != 'n' ||
            !text(request.replacement, sizeof(request.replacement), optarg) ||
            getopt_long(argc, argv, "n:", options, nullptr) != -1 || optind != argc - 1 ||
            !text(request.name, sizeof(request.name), argv[optind]))
            return usage(name);
        request.operation = TU_GROUP_RENAME;
    } else if (!strcmp(name, "groupadd")) {
        static const option options[] = {
            {"system", no_argument, nullptr, 'r'}, {"force", no_argument, nullptr, 'f'}, {}};
        for (int c; (c = getopt_long(argc, argv, "rf", options, nullptr)) != -1;) {
            if (c == 'r')
                request.flags |= TU_USER_CREATE_SYSTEM;
            else if (c == 'f')
                force = true;
            else
                return usage(name);
        }
        if (optind != argc - 1 || !text(request.name, sizeof(request.name), argv[optind]))
            return usage(name);
        request.operation = TU_GROUP_ADD;
    } else if (!strcmp(name, "userdel") || !strcmp(name, "groupdel")) {
        if (argc != 2 || !text(request.name, sizeof(request.name), argv[1]))
            return usage(name);
        request.operation = !strcmp(name, "userdel") ? TU_USER_DELETE : TU_GROUP_DELETE;
    } else {
        const bool add = !strcmp(name, "useradd");
        if (!add && strcmp(name, "usermod"))
            return usage(name);
        request.operation = add ? TU_USER_ADD : TU_USER_MODIFY;
        request.gid = UINT32_MAX; // Private group by default; never implicitly join root.
        static const option options[] = {{"system", no_argument, nullptr, 'R'},
                                         {"remove", no_argument, nullptr, 'x'},
                                         {"append", no_argument, nullptr, 'a'},
                                         {"groups", required_argument, nullptr, 'G'},
                                         {"gid", required_argument, nullptr, 'g'},
                                         {"login", required_argument, nullptr, 'l'},
                                         {"home", required_argument, nullptr, 'd'},
                                         {"home-dir", required_argument, nullptr, 'd'},
                                         {"shell", required_argument, nullptr, 's'},
                                         {"comment", required_argument, nullptr, 'c'},
                                         {"lock", no_argument, nullptr, 'L'},
                                         {"unlock", no_argument, nullptr, 'U'},
                                         {"create-home", no_argument, nullptr, 'm'},
                                         {"no-create-home", no_argument, nullptr, 'M'},
                                         {}};
        bool no_home = false;
        unsigned seen = 0;
        for (int c; (c = getopt_long(argc, argv, "rmMaG:g:l:d:s:c:LU", options, nullptr)) != -1;) {
            unsigned field = 0;
            switch (c) {
            case 'r':
            case 'R':
            case 'x':
                if ((add && c == 'x') || (!add && c == 'R'))
                    return usage(name);
                request.flags |= add ? unsigned(TU_USER_CREATE_SYSTEM) : unsigned(TU_GROUPS_REMOVE);
                break;
            case 'a':
                if (add)
                    return usage(name);
                request.flags |= TU_GROUPS_APPEND;
                break;
            case 'G':
                if (list)
                    return usage(name);
                list = optarg;
                request.flags |= TU_GROUPS_SET;
                break;
            case 'M':
            case 'm':
                if (!add)
                    return usage(name);
                if (c == 'M')
                    no_home = true;
                else
                    request.flags |= TU_USER_CREATE_HOME;
                break;
            case 'L':
            case 'U':
                if (add)
                    return usage(name);
                field = c == 'L' ? TU_USER_EDIT_LOCK : TU_USER_EDIT_UNLOCK;
                break;
            case 'd':
                field = TU_USER_EDIT_HOME;
                if (!text(request.home, sizeof(request.home), optarg))
                    return usage(name);
                break;
            case 's':
                field = TU_USER_EDIT_SHELL;
                if (!text(request.shell, sizeof(request.shell), optarg))
                    return usage(name);
                break;
            case 'c':
                field = TU_USER_EDIT_DESCRIPTION;
                if (!text(request.description, sizeof(request.description), optarg))
                    return usage(name);
                break;
            case 'l':
                field = TU_USER_EDIT_NAME;
                if (add || !text(request.replacement, sizeof(request.replacement), optarg))
                    return usage(name);
                break;
            case 'g': {
                field = TU_USER_EDIT_GROUP;
                if (*optarg && strspn(optarg, "0123456789") == strlen(optarg)) {
                    const auto id = strtoul(optarg, nullptr, 10);
                    if (id >= UINT32_MAX)
                        return usage(name);
                    request.gid = id;
                } else {
                    tunix_user_request lookup{};
                    lookup.operation = TU_GROUP_LOOKUP;
                    if (!text(lookup.name, sizeof(lookup.name), optarg))
                        return usage(name);
                    tunix_user_reply group{};
                    if ((error = invoke(client, lookup, group)))
                        goto done;
                    request.gid = group.gid;
                }
                break;
            }
            default:
                return usage(name);
            }
            if (seen & field)
                return usage(name);
            seen |= field;
        }
        if (!add)
            request.flags |= seen;
        const auto change = request.flags & (TU_GROUPS_APPEND | TU_GROUPS_REMOVE);
        if ((change && (!list || !*list || change == (TU_GROUPS_APPEND | TU_GROUPS_REMOVE))) ||
            (no_home && (request.flags & TU_USER_CREATE_HOME)) ||
            ((seen & TU_USER_EDIT_LOCK) && (seen & TU_USER_EDIT_UNLOCK)) ||
            (!add && !request.flags) || optind != argc - 1 ||
            !text(request.name, sizeof(request.name), argv[optind]))
            return usage(name);
        if (add) {
            const bool system = request.flags & TU_USER_CREATE_SYSTEM;
            if (!request.home[0]) {
                if (system && !(request.flags & TU_USER_CREATE_HOME))
                    strcpy(request.home, "/nonexistent");
                else
                    snprintf(request.home, sizeof(request.home), "/home/%s", request.name);
            }
            if (!request.shell[0])
                strcpy(request.shell, system                         ? "/usr/sbin/nologin"
                                      : access("/usr/bin/zsh", X_OK) ? "/bin/sh"
                                                                     : "/usr/bin/zsh");
        }
    }
    // Prompt only after parsing. Keep the original revision so a concurrent
    // rename during authentication cannot retarget a resolved primary group.
    if ((error = authorize(client, reply)))
        goto done;
    error = submit(client, request, reply, list);
    if (force && error == EEXIST && !(reply.flags & TU_USER_DEGRADED))
        error = 0;
done:
    if (error) {
        errno = error;
        perror(name);
    }
    return error ? 1 : 0;
}
