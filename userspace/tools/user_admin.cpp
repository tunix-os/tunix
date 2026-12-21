#include "../services/user/client.hpp"
#include "../services/user/prompt.hpp"
#include <tunix.h>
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

int invoke(Client& client, tunix_user_request& request, tunix_user_reply& reply) {
    if (client.call(request, reply))
        return errno;
    if (reply.error && (reply.flags & TU_USER_DEGRADED))
        fputs("Account state may already be committed; repair/restart user-srv before retrying.\n",
              stderr);
    return reply.error;
}

int usage(const char* name) {
    fprintf(stderr,
            "%s: native account tools\n"
            "  userctl status | member GROUP USER add|remove\n"
            "  useradd [-r|--system] [-m] [-g GROUP] [-d HOME] [-s SHELL] [-c DESCRIPTION] NAME\n"
            "  usermod [-l NAME] [-g GROUP] [-d HOME] [-s SHELL] [-c DESCRIPTION] [-L|-U] USER\n"
            "  userdel USER; groupadd [-r|--system] GROUP; groupmod -n NAME GROUP; groupdel GROUP\n"
            "  passwd [USER]; who; users\n"
            "System IDs are reserved for services. Login IDs start at 1000.\n"
            "Members of admin can manage all local accounts, including root.\n",
            name);
    return 2;
}

bool system_option(const char* option) {
    return !strcmp(option, "-r") || !strcmp(option, "--system");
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
    // Read-only status does not require a password. Mutations remain ordinary
    // userspace calls: the provider applies policy, never a client setuid step.
    if (strcmp(name, "userctl") || argc != 2 || strcmp(argv[1], "status")) {
        if ((error = authorize(client, reply)))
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
        if (argc != 4 || strcmp(argv[1], "-n") ||
            !text(request.name, sizeof(request.name), argv[3]) ||
            !text(request.replacement, sizeof(request.replacement), argv[2]))
            return usage(name);
        request.operation = TU_GROUP_RENAME;
    } else if (!strcmp(name, "groupadd")) {
        if (argc == 3 && system_option(argv[1]))
            request.flags = TU_USER_CREATE_SYSTEM;
        else if (argc != 2)
            return usage(name);
        if (!text(request.name, sizeof(request.name), argv[argc - 1]))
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
        int index = 1;
        while (index < argc && argv[index][0] == '-') {
            const char* option = argv[index++];
            if (system_option(option) && add) {
                request.flags |= TU_USER_CREATE_SYSTEM;
                continue;
            }
            if (!strcmp(option, "-m") && add) {
                request.flags |= TU_USER_CREATE_HOME;
                continue;
            }
            if (!strcmp(option, "-L") || !strcmp(option, "-U")) {
                if (add)
                    return usage(name);
                request.flags |= !strcmp(option, "-L") ? TU_USER_EDIT_LOCK : TU_USER_EDIT_UNLOCK;
                continue;
            }
            if (index == argc)
                return usage(name);
            const char* argument = argv[index++];
            unsigned flag = 0;
            bool valid = true;
            if (!strcmp(option, "-d")) {
                flag = TU_USER_EDIT_HOME;
                valid = text(request.home, sizeof(request.home), argument);
            } else if (!strcmp(option, "-s")) {
                flag = TU_USER_EDIT_SHELL;
                valid = text(request.shell, sizeof(request.shell), argument);
            } else if (!strcmp(option, "-c")) {
                flag = TU_USER_EDIT_DESCRIPTION;
                valid = text(request.description, sizeof(request.description), argument);
            } else if (!strcmp(option, "-l") && !add) {
                flag = TU_USER_EDIT_NAME;
                valid = text(request.replacement, sizeof(request.replacement), argument);
            } else if (!strcmp(option, "-g")) {
                tunix_user_request lookup{};
                lookup.operation = TU_GROUP_LOOKUP;
                valid = text(lookup.name, sizeof(lookup.name), argument);
                tunix_user_reply group{};
                if (valid && !(error = invoke(client, lookup, group))) {
                    request.gid = group.gid;
                    flag = TU_USER_EDIT_GROUP;
                } else
                    valid = false;
            } else
                valid = false;
            if (!valid)
                return usage(name);
            if (!add)
                request.flags |= flag;
        }
        if (index != argc - 1 || !text(request.name, sizeof(request.name), argv[index]))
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
    error = invoke(client, request, reply);
done:
    if (error) {
        errno = error;
        perror(name);
    }
    return error ? 1 : 0;
}
