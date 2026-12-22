// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "../services/user/client.hpp"
#include "../services/user/prompt.hpp"
#include <tunix/account_exec.h>
#include <tunix.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

int account_relay(int, pid_t);

namespace {
using service::users::Client;
constexpr int password_required = -1; // Local result, distinct from positive errno.

struct Options {
    bool sudo, noninteractive = false, shell = false, login = false;
    bool cache = false;
    unsigned action = 0;
    const char* user = nullptr;
    const char* command = nullptr; // su -c is the only string interpreted as shell code.
    char** arguments = nullptr;

    bool parse(int argc, char** argv) {
        shell = !sudo;
        int i = 1;
        for (; i < argc; ++i) {
            const char* arg = argv[i];
            if (!strcmp(arg, "--")) {
                ++i;
                break;
            }
            if (!sudo) {
                if (!strcmp(arg, "-") || !strcmp(arg, "-l") || !strcmp(arg, "--login"))
                    login = true;
                else if ((!strcmp(arg, "-c") || !strcmp(arg, "--command")) && !command &&
                         ++i < argc)
                    command = argv[i];
                else if (*arg != '-' && !user)
                    user = arg;
                else
                    return false;
                continue;
            }
            if (*arg != '-' || !arg[1])
                break;
            for (const char* at = arg + 1; *at; ++at) {
                if (*at == 'u') {
                    if (user || (!at[1] && ++i >= argc))
                        return false;
                    user = at[1] ? at + 1 : argv[i];
                    break;
                }
                if (*at == 'n')
                    noninteractive = true;
                else if ((*at == 'i' || *at == 's') && !shell) {
                    shell = true;
                    login = *at == 'i';
                } else if (!cache && (*at == 'v' || *at == 'k' || *at == 'K' || *at == 'l')) {
                    cache = true;
                    action = *at == 'k'   ? TU_USER_FORGET
                             : *at == 'K' ? TU_USER_FORGET_ALL
                             : *at == 'l' ? TU_USER_LIST
                                          : 0;
                } else
                    return false;
            }
        }
        if (!sudo && i < argc && !user)
            user = argv[i++];
        if (cache && (user || shell || i < argc))
            return false;
        if (!user)
            user = "root";
        arguments = argv + i;
        return *user && strlen(user) < sizeof(tunix_account_request::name) &&
               (sudo ? (cache || shell || i < argc) : i == argc);
    }
};

long control(unsigned op, const void* data = nullptr) {
    return tunix_syscall6(TU_LOGIN_CONTROL, op, uintptr_t(data), 0, 0, 0, 0);
}

int authorize(Client& client, const Options& options, uint64_t serial) {
    tunix_user_request request{};
    request.operation = serial ? TU_USER_EXEC : TU_USER_SUDO_CACHE;
    request.flags = options.action;
    request.revision = serial;
    tunix_user_reply reply{};
    if (client.call(request, reply))
        return errno;
    if (reply.error || reply.flags != TU_USER_NEED_PASSWORD)
        return reply.error;
    if (options.noninteractive)
        return password_required;
    if (!service::users::signals())
        return errno;
    // Never consume command stdin. Do not keep a terminal descriptor open
    // across the privileged exec, even when running through a pipeline.
    const int fd = open("/dev/tty", O_RDWR | O_CLOEXEC);
    if (fd < 0)
        return errno;
    const char* prompt = options.sudo ? "[sudo] Your password: " : "Password: ";
    const bool read =
        service::users::response(prompt, request.password, sizeof(request.password), true, fd, fd);
    const int error = read ? 0 : errno;
    close(fd);
    request.flags = TU_USER_VERIFY;
    int result = error;
    if (!result)
        result = client.call(request, reply) ? errno : reply.error;
    explicit_bzero(&request, sizeof(request));
    return result;
}

// Never search the caller's PATH. Explicit relative paths resolve against the
// original cwd. The kernel pins this image and checks target execute access.
int program(const char* name, char (&path)[TU_PATH_MAX]) {
    if (!*name || strlen(name) >= sizeof(path))
        return *name ? ENAMETOOLONG : ENOENT;
    if (strchr(name, '/')) {
        strcpy(path, name);
        return 0;
    }
    int result = ENOENT;
    for (auto* at = TUNIX_ACCOUNT_PATH; *at;) {
        const char* directory = at;
        while (*at && *at != ':')
            ++at;
        const int length = int(at - directory);
        if (*at)
            ++at;
        if (snprintf(path, sizeof(path), "%.*s/%s", length, directory, name) >= int(sizeof(path)))
            continue;
        if (!access(path, X_OK))
            return 0;
        if (errno == EACCES)
            result = EACCES;
    }
    return result;
}

int shell(Client& client, const char* user, char* path) {
    tunix_user_request lookup{};
    lookup.operation = TU_USER_LOOKUP;
    strcpy(lookup.name, user);
    tunix_user_reply reply{};
    // A metadata-only lookup does not need a second descriptor when the
    // group vector is large. The provider installs all groups at approval.
    if (client.call(lookup, reply))
        return errno;
    if (reply.error)
        return reply.error;
    if (*reply.shell != '/' || !strrchr(reply.shell, '/')[1])
        return EACCES;
    strcpy(path, reply.shell);
    return 0;
}

int run(const Options& options, bool pty) {
    Client client;
    if (client.connect_login())
        return errno;
    if (options.cache)
        return authorize(client, options, 0);

    tunix_account_request launch{};
    launch.version = TUNIX_ACCOUNT_EXEC_VERSION;
    launch.size = sizeof(launch);
    launch.purpose = options.sudo ? TU_USER_SUDO : TU_USER_SU;
    launch.flags = (options.login ? TU_ACCOUNT_LOGIN : 0) | (options.shell ? TU_ACCOUNT_SHELL : 0) |
                   (pty ? TU_ACCOUNT_PTY : 0);
    strcpy(launch.name, options.user);
    launch.storage = -1;
    if (const char* value = getenv("TUNIX_STORAGE_FD")) {
        char* end = nullptr;
        const long fd = strtol(value, &end, 10);
        if (end && !*end && fd >= 3 && fd <= INT32_MAX && fcntl(int(fd), F_GETFD) >= 0)
            launch.storage = int(fd);
    }

    char path[TU_PATH_MAX], shell_name[sizeof(tunix_user_reply::shell) + 1];
    const char** vector = nullptr;
    if (options.shell) {
        if (const int error = shell(client, options.user, path))
            return error;
        const char* base = strrchr(path, '/') + 1;
        snprintf(shell_name, sizeof(shell_name), "%s%s", options.login ? "-" : "", base);
        size_t count = 0;
        while (options.arguments[count])
            ++count;
        vector = static_cast<const char**>(calloc(count + 5, sizeof(const char*)));
        if (!vector)
            return ENOMEM;
        vector[0] = shell_name;
        if (options.command || count) {
            vector[1] = "-c";
            // Preserve argument boundaries for sudo -i/-s. Never interpolate
            // the supplied argv into a string for the login shell to parse.
            vector[2] = options.command ? options.command : "exec \"$@\"";
            vector[3] = base;
            for (size_t i = 0; i < count; ++i)
                vector[4 + i] = options.arguments[i];
        }
        launch.argv = uintptr_t(vector);
    } else {
        if (const int error = program(*options.arguments, path))
            return error;
        launch.argv = uintptr_t(options.arguments);
    }
    launch.path = uintptr_t(path);

    char* environment[] = {nullptr, nullptr, nullptr, nullptr};
    unsigned count = 0;
    for (char** item = environ; *item && count < 3; ++item)
        if (!strncmp(*item, "TERM=", 5) || !strncmp(*item, "COLORTERM=", 10) ||
            !strncmp(*item, "LANG=", 5))
            environment[count++] = *item;
    launch.environment = uintptr_t(environment);
    const long serial = control(TU_LOGIN_PREPARE, &launch);
    free(vector);
    if (serial < 0)
        return int(-serial);
    const int error = authorize(client, options, uint64_t(serial));
    if (error || service::users::interrupted) {
        control(TU_LOGIN_DISCARD);
        return error ? error : EINTR;
    }
    client.close();
    return int(-control(TU_LOGIN_EXEC));
}

bool interactive() {
    const auto group = getpgrp();
    for (int fd = 0; fd < 3; ++fd)
        if (tcgetpgrp(fd) != group)
            return false;
    return true;
}
}

int account_switch_main(int argc, char** argv, bool sudo) {
    const char* tool = sudo ? "sudo" : "su";
    Options options{sudo};
    const bool help = argc == 2 && (!strcmp(argv[1], "-h") || !strcmp(argv[1], "--help"));
    if (help || !options.parse(argc, argv)) {
        fputs(sudo ? "usage: sudo [-n] [-u USER] [--] COMMAND [ARG ...]\n"
                     "       sudo [-n] [-u USER] -i|-s [--] [COMMAND [ARG ...]]\n"
                     "       sudo [-n] -v | -k | -K | -l\n"
                   : "usage: su [-l|-|--login] [USER] [-c COMMAND]\n",
              help ? stdout : stderr);
        return help ? 0 : 2;
    }
    const bool pty = !options.cache && interactive();
    if (pty) {
        int link[2];
        // An inherited SIG_IGN would auto-reap the monitor and lose the
        // target's exit status. Only the relay introduces this extra child.
        if (signal(SIGCHLD, SIG_DFL) == SIG_ERR ||
            socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, link)) {
            perror(tool);
            return 1;
        }
        // Fork before opening the account conversation. Only the child
        // prepares a launch, authenticates, and consumes the approval.
        const pid_t child = fork();
        if (child < 0) {
            perror(tool);
            return 1;
        }
        if (child) {
            close(link[1]);
            return account_relay(link[0], child);
        }
        close(link[0]);
        if (dup2(link[1], 0) < 0) {
            perror(tool);
            return 1;
        }
        close(link[1]);
    }
    const int error = run(options, pty);
    if (!error) {
        if (options.action == TU_USER_LIST)
            puts("Machine administrator: any command as any local account.");
        return 0;
    }
    if (error == password_required)
        fprintf(stderr, "%s: a password is required\n", tool);
    else if (error == EACCES)
        fprintf(stderr, "%s: authentication or access denied\n", tool);
    else
        fprintf(stderr, "%s: %s\n", tool, strerror(error));
    return error == ENOENT ? 127 : error == ENOEXEC ? 126 : 1;
}
