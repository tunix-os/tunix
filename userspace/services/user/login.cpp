// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "client.hpp"
#include "prompt.hpp"
#include <tunix/login.h>
#include <tunix/account_exec.h>
#include <tunix/greeter.h>
#include <sys/socket.h>
#include <tunix/capability.h>
#include <tunix.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <termios.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <initializer_list>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <unistd.h>

namespace {
using service::users::Client;
using service::users::interrupted;
bool graphical;
// Init reserves fd 8 for policy's retirement receipt and fd 9 for the UI.
constexpr int dialog = 9;

bool response(const char* label, char* output, size_t capacity, bool secret) {
    if (!graphical)
        return service::users::response(label, output, capacity, secret);
    tunix_greeter_prompt question{};
    question.operation = secret ? TU_GREETER_SECRET : TU_GREETER_PROMPT;
    question.capacity = capacity;
    if (strlen(label) >= sizeof(question.label))
        return false;
    strcpy(question.label, label);
    if (send(dialog, &question, sizeof(question), MSG_NOSIGNAL) != sizeof(question)) {
        errno = EIO;
        return false;
    }
    const auto length = recv(dialog, output, capacity, MSG_TRUNC);
    if (length > 0 && size_t(length) <= capacity && !output[length - 1] &&
        strlen(output) == size_t(length - 1))
        return true;
    explicit_bzero(output, capacity);
    errno = EIO;
    return false;
}

using service::users::signals;

bool reset_terminal() {
    termios sane{};
    sane.c_iflag = ICRNL;
    sane.c_oflag = OPOST | ONLCR;
    sane.c_cflag = CS8 | CREAD | CLOCAL;
    sane.c_lflag = ICANON | ISIG | IEXTEN | ECHO | ECHOE | ECHOK | ECHOCTL;
    sane.c_ispeed = sane.c_ospeed = B38400;
    sane.c_cc[VINTR] = 3;
    sane.c_cc[VQUIT] = 28;
    sane.c_cc[VSUSP] = 26;
    sane.c_cc[VEOF] = 4;
    sane.c_cc[VERASE] = 127;
    sane.c_cc[VKILL] = 21;
    sane.c_cc[VLNEXT] = 22;
    sane.c_cc[VMIN] = 1;
    return !tcsetattr(0, TCSAFLUSH, &sane);
}

int scope() {
    const char* value = getenv("TUNIX_USER_FD");
    if (!value || !*value)
        return -1;
    char* end = nullptr;
    const long fd = strtol(value, &end, 10);
    return end && !*end && fd >= 3 && fd <= INT32_MAX ? int(fd) : -1;
}

bool exchange(Client& client, tunix_user_request& request, tunix_user_reply& reply,
              int* groups_descriptor = nullptr) {
    if (groups_descriptor)
        request.flags |= TU_USER_EXTENDED_GROUPS;
    if (client.call(request, reply, 30000, -1, groups_descriptor)) {
        dprintf(2, "login: account service unavailable (%d)\n", errno);
        return false;
    }
    return true;
}

bool setup(Client& client, uint64_t revision) {
    tunix_user_request request{};
    request.operation = TU_USER_SETUP;
    request.revision = revision;
    dprintf(1, "Create the first administrator account. Root login starts locked.\n"
               "After login, use sudo -i with your own password for a root shell.\n");
    bool ready =
        response("Administrator name: ", request.name, sizeof(request.name), false) &&
        response("New password: ", request.password, sizeof(request.password), true) &&
        response("Retype password: ", request.new_password, sizeof(request.new_password), true);
    if (!ready) {
        explicit_bzero(&request, sizeof(request));
        return false;
    }
    if (!request.password[0] || strcmp(request.password, request.new_password)) {
        dprintf(1, "Passwords must be nonempty and match.\n");
        explicit_bzero(&request, sizeof(request));
        errno = EINVAL;
        return false;
    }
    tunix_user_reply reply{};
    const bool transported = !client.connect(scope()) && exchange(client, request, reply);
    explicit_bzero(&request, sizeof(request));
    if (!transported)
        return false;
    if (reply.error) {
        dprintf(2, "login: account setup failed (%d)%s\n", reply.error,
                reply.flags & TU_USER_DEGRADED ? "; committed state needs repair" : "");
        errno = reply.error;
        return false;
    }
    dprintf(1, "Administrator created. Please log in.\n\n");
    return true;
}

bool terminal_owner(const tunix_user_reply& reply) {
    tunix_login_terminal owner{TUNIX_LOGIN_VERSION, sizeof(owner),   reply.uid, reply.gid, 0600, 0,
                               reply.terminal,      reply.generation};
    if (!ioctl(0, TUNIX_TTY_SET_OWNER, &owner))
        return true;
    if (errno != ENOTSUP)
        return false;
    return !fchown(0, reply.uid, reply.gid) && !fchmod(0, 0600);
}

// /run is system-owned. Never follow a link or change the owner of an
// existing entry. Unavailable optional storage must not prevent login.
void media_directory(const tunix_user_reply& account) {
    if (!mkdir("/run/media", 0755)) {
        if (chmod("/run/media", 0755))
            return;
    } else if (errno != EEXIST) {
        return;
    }
    struct stat parent;
    if (lstat("/run/media", &parent) || !S_ISDIR(parent.st_mode) || parent.st_uid ||
        (parent.st_mode & 022))
        return;
    char name[sizeof("/run/media/") + 10];
    snprintf(name, sizeof(name), "/run/media/%u", account.uid);
    if (!mkdir(name, 0700) && chown(name, account.uid, account.gid))
        rmdir(name);
}

[[noreturn]] void shell(const tunix_user_reply& account, int groups_descriptor) {
    size_t groups_bytes = 0;
    const uint32_t* groups = account.groups;
    if (groups_descriptor >= 0) {
        groups_bytes = (size_t(account.group_count) * sizeof(*groups) + 4095) & ~size_t(4095);
        auto* backing = mmap(nullptr, groups_bytes, PROT_READ, MAP_SHARED, groups_descriptor, 0);
        close(groups_descriptor);
        if (backing == MAP_FAILED)
            _exit(1);
        groups = static_cast<const uint32_t*>(backing);
    }
    // The provider chose these strings; never inherit a privileged environment
    // (LD_*, IFS, PATH overrides, BASH_ENV, etc.) into the new account's shell.
    // Selected connection directories are explicit descriptor capabilities.
    const bool nic = getenv("TUNIX_ETHERNET_FD") != nullptr;
    const bool has_compat_scope = getenv("TUNIX_COMPAT_FD") != nullptr;
    // Init delegates this factory to root consoles. Drop the descriptor itself
    // before starting a regular session, even when its shell ignores the environment.
    if (has_compat_scope && account.uid && close(4))
        _exit(1);
    const bool users = getenv("TUNIX_USER_FD") != nullptr;
    const bool storage = getenv("TUNIX_STORAGE_FD") != nullptr;
    if (clearenv() || setenv("HOME", account.home, 1) || setenv("USER", account.name, 1) ||
        setenv("LOGNAME", account.name, 1) || setenv("SHELL", account.shell, 1) ||
        setenv("PATH", TUNIX_ACCOUNT_PATH, 1) || setenv("TERM", "tunix", 1) ||
        setenv("LANG", "C.UTF-8", 1) || setenv("PS1", "tunix$ ", 1) ||
        (nic && setenv("TUNIX_ETHERNET_FD", "3", 1)) ||
        (has_compat_scope && !account.uid && setenv("TUNIX_COMPAT_FD", "4", 1)) ||
        (users && setenv("TUNIX_USER_FD", "5", 1)) ||
        (storage && setenv("TUNIX_STORAGE_FD", "6", 1))) {
        perror("login environment");
        _exit(1);
    }
    if (close_range(storage ? 7 : 6, UINT32_MAX, 0))
        _exit(1);
    if (storage)
        media_directory(account);
    // Check every credential step, including saved IDs; no shell may run after
    // a partially successful drop. Existing kernel W^X/CET/exec policy applies.
    if (tunix_device_rights_limit(0) || setgroups(account.group_count, groups) ||
        setresgid(account.gid, account.gid, account.gid) ||
        setresuid(account.uid, account.uid, account.uid) || chdir(account.home) || interrupted) {
        perror("login account setup");
        _exit(1);
    }
    if (groups_bytes)
        munmap(const_cast<uint32_t*>(groups), groups_bytes);
    umask(0022);
    struct sigaction action{};
    action.sa_handler = SIG_DFL;
    sigemptyset(&action.sa_mask);
    for (int signal : {SIGINT, SIGQUIT, SIGTERM, SIGHUP, SIGTSTP})
        if (sigaction(signal, &action, nullptr))
            _exit(1);
    const char* name = strrchr(account.shell, '/');
    name = name ? name + 1 : account.shell;
    char login_name[258];
    snprintf(login_name, sizeof(login_name), "-%s", name);
    char* arguments[]{login_name, nullptr};
    if (graphical) {
        execl("/usr/bin/startwayland", "startwayland", nullptr);
        perror("graphical login session");
        _exit(1);
    }
    execve(account.shell, arguments, environ);
    perror("login shell");
    _exit(1);
}
}

int account_pty_main(int argc, char** argv);

extern "C" int main(int argc, char** argv) {
    if (argc >= 3 && !strcmp(argv[0], "tunix-account-pty"))
        return account_pty_main(argc, argv);
    graphical = getenv("TUNIX_GREETER_FD") != nullptr;
    const bool autologin = argc == 2 && !strcmp(argv[1], "--autologin=root");
    if ((argc != 1 && !autologin) || getuid() || geteuid() || getgid() || scope() < 0)
        return 77;
    if ((getsid(0) != getpid() && setsid() != getpid()) ||
        (tcgetsid(0) != getpid() && ioctl(0, TIOCSCTTY, 0)) || !signals() || !reset_terminal()) {
        perror("login terminal");
        return 1;
    }
    for (;;) {
        interrupted = 0;
        Client client;
        if (client.connect(scope())) {
            perror("login service");
            return 1;
        }
        tunix_user_request request{};
        tunix_user_reply reply{};
        request.operation = TU_USER_STATUS;
        if (!exchange(client, request, reply) || reply.error || (reply.flags & TU_USER_DEGRADED))
            return 1;
        // Status is a separate transaction. A console prompt may sit idle
        // indefinitely, while user-srv deliberately expires idle connections.
        client.close();
        if (!autologin && (reply.flags & TU_USER_NEEDS_SETUP)) {
            const bool created = setup(client, reply.revision);
            if (interrupted && interrupted != SIGINT)
                return 1;
            if (!created && (errno == ENODATA || errno == EIO || errno == ECONNRESET))
                return 1;
            continue;
        }
        request = {};
        request.operation = autologin ? TU_USER_LOOKUP : TU_USER_AUTHENTICATE;
        if (autologin) {
            strcpy(request.name, "root");
        } else {
            utsname host{};
            char prompt[96];
            snprintf(prompt, sizeof(prompt), "%s login: ", !uname(&host) ? host.nodename : "tunix");
            if (!response(graphical ? "login: " : prompt, request.name, sizeof(request.name),
                          false) ||
                !response("Password: ", request.password, sizeof(request.password), true)) {
                explicit_bzero(&request, sizeof(request));
                if (interrupted == SIGINT)
                    continue;
                return 1;
            }
            request.purpose = TU_USER_LOGIN;
        }
        char attempted_name[33];
        strcpy(attempted_name, request.name);
        int authentication_groups = -1;
        // Authenticate once on a fresh, verified connection. Keep it through
        // session admission, which uses the conversation's authentication state.
        const bool connected = !client.connect(scope());
        if (!connected)
            perror("login service");
        const bool transported =
            connected && exchange(client, request, reply, &authentication_groups);
        if (authentication_groups >= 0)
            close(authentication_groups);
        explicit_bzero(&request, sizeof(request));
        if (!transported)
            return 1;
        if (interrupted)
            continue;
        if (reply.password_change_required && !autologin) {
            dprintf(1, "Password change required.\n");
            tunix_user_request change{};
            change.operation = TU_USER_PASSWORD;
            change.revision = reply.revision;
            strcpy(change.name, attempted_name);
            const bool entered =
                response("New password: ", change.new_password, sizeof(change.new_password),
                         true) &&
                response("Retype password: ", change.password, sizeof(change.password), true);
            bool changed = false;
            if (entered && change.new_password[0] &&
                !strcmp(change.password, change.new_password)) {
                tunix_user_reply result{};
                changed = exchange(client, change, result) && !result.error;
            }
            explicit_bzero(&change, sizeof(change));
            dprintf(1,
                    changed ? "Password updated. Please log in.\n" : "Password change failed.\n");
            if (interrupted && interrupted != SIGINT)
                return 1;
            continue;
        }
        if (reply.error || !reply.group_count || reply.uid == UINT32_MAX ||
            reply.gid == UINT32_MAX) {
            if (graphical) {
                tunix_greeter_prompt notice{};
                notice.operation = TU_GREETER_NOTICE;
                strcpy(notice.label, "Login incorrect.");
                if (send(dialog, &notice, sizeof(notice), MSG_NOSIGNAL) != sizeof(notice))
                    return 1;
            } else
                dprintf(1, "Login incorrect.\n");
            continue;
        }
        if (graphical) {
            const char finish = TU_GREETER_FINISH;
            char ack;
            if (send(dialog, &finish, 1, MSG_NOSIGNAL) != 1 || recv(8, &ack, 1, MSG_TRUNC) != 1 ||
                ack != TU_GREETER_RETIRED)
                return 1;
            close(dialog);
            close(8);
        }
        tunix_login_identity identity{};
        identity.version = TUNIX_LOGIN_VERSION;
        identity.size = sizeof(identity);
        identity.uid = reply.uid;
        strcpy(identity.name, reply.name);
        if (tunix_login_control(TU_LOGIN_SET, &identity)) {
            perror("login identity");
            return 1;
        }
        auto established = tunix_login_identity{};
        established.version = TUNIX_LOGIN_VERSION;
        established.size = sizeof(established);
        if (tunix_login_control(TU_LOGIN_GET, &established))
            return 1;
        tunix_user_request registration{};
        registration.operation = TU_USER_SESSION_OPEN;
        registration.revision = reply.revision;
        auto& record = registration.session_record;
        record.identity = established.identity;
        record.terminal = established.terminal;
        record.generation = established.generation;
        record.pid = getpid();
        record.uid = reply.uid;
        strcpy(record.name, reply.name);
        char terminal_name[64];
        if (ttyname_r(0, terminal_name, sizeof(terminal_name))) {
            strcpy(record.terminal_name, "console");
        } else {
            const char* name =
                !strncmp(terminal_name, "/dev/", 5) ? terminal_name + 5 : terminal_name;
            snprintf(record.terminal_name, sizeof(record.terminal_name), "%s", name);
        }
        tunix_user_reply admission{};
        int session_groups = -1;
        if (!exchange(client, registration, admission, &session_groups) || admission.error ||
            admission.session != established.identity || admission.uid != reply.uid ||
            !admission.group_count || interrupted) {
            dprintf(2, "login: session admission failed (%d)\n", admission.error);
            return 1;
        }
        if (!terminal_owner(admission)) {
            perror("login terminal ownership");
            return 1;
        }
        if (getenv("TUNIX_LOGIN_NOTIFY_FD")) {
            // One atomic record to the supervising init. The shell never
            // inherits the write end, even when it is a root login shell.
            static_assert(sizeof(admission.session_record) <= 512);
            ssize_t sent;
            do {
                sent = write(7, &admission.session_record, sizeof(admission.session_record));
            } while (sent < 0 && errno == EINTR);
            close(7);
            if (sent != sizeof(admission.session_record))
                return 1;
        }
        client.close();
        shell(admission, session_groups);
    }
}
