// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <tunix.h>
#include <tunix/confinement.h>
#include <tunix/cap_profile.h>
#include <tunix/linux_runtime.h>
#include <tunix/capability.h>
#include <dirent.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <termios.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

namespace {
int usage() {
    dprintf(
        2,
        "usage: linux-run --approve SHA256 | --withdraw SHA256\n"
        "       linux-run [--qualified | --external] [--installed | --runtime DIR | --standalone | --interpreter FILE] [--library /NAME FILE]...\n"
        "                 [--read-only DIR /TARGET | --read-write DIR /TARGET]... [--cwd /GUEST] [--argv0 NAME]\n"
        "                 [--no-tmp] [--no-direct] [--wayland] [--render] [--session-bus] [--compat] [--tty] [--children] [--network | --dns] [--local] [--fd-passing] [--ipc] [--] PROGRAM [ARG...]\n");
    return 2;
}

int failure(const char* subject) {
    dprintf(2, "linux-run: %s: %s\n", subject, strerror(errno));
    return 126;
}

// Connect in the native supervisor's login context. The worker never
// sees the host runtime directory or a reusable service discovery handle.
int display_connection() {
    const auto* runtime = getenv("XDG_RUNTIME_DIR");
    const auto* name = getenv("WAYLAND_DISPLAY");
    if (!name)
        name = "wayland-0";
    if (!runtime || *runtime != '/' || !*name || strchr(name, '/') || !strcmp(name, ".") ||
        !strcmp(name, "..")) {
        errno = EINVAL;
        return -1;
    }
    struct stat info{};
    if (lstat(runtime, &info))
        return -1;
    if (!S_ISDIR(info.st_mode) || info.st_uid != geteuid() || (info.st_mode & 0077)) {
        errno = EACCES;
        return -1;
    }
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    const auto size = snprintf(address.sun_path, sizeof(address.sun_path), "%s/%s", runtime, name);
    if (size < 0 || size_t(size) >= sizeof(address.sun_path)) {
        errno = ENAMETOOLONG;
        return -1;
    }
    const int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0 || connect(fd, reinterpret_cast<sockaddr*>(&address),
                          offsetof(sockaddr_un, sun_path) + size_t(size) + 1))
        return -1;
    return fd;
}

int publish(const char* command, const char* digest) {
    // Deliberately require an explicit measurement from the qualification
    // report. Installing a package is never permission to run unmarked code.
    uint8_t bytes[32]{};
    const char digits[] = "0123456789abcdef";
    if (strlen(digest) != sizeof(bytes) * 2)
        return usage();
    for (size_t i = 0; i < sizeof(bytes) * 2; ++i) {
        const auto* value = strchr(digits, digest[i]);
        if (!value)
            return usage();
        bytes[i / 2] = bytes[i / 2] * 16 + (value - digits);
    }
    const auto op = !strcmp(command, "--approve") ? TU_CAP_LINUX_APPROVE : TU_CAP_LINUX_WITHDRAW;
    const long result = tunix_syscall6(TU_CAP_PROFILE, op, uintptr_t(bytes), 0, 0, 0, 0);
    if (result >= 0)
        return 0;
    errno = -result;
    return failure(command);
}

// Catalog names are guest-absolute. Traverse each component relative to a
// pinned directory, rejecting aliases and upward jumps even in package data.
// A name in an installed package cannot be interpreted as a supervisor path.
int beneath(int base, const char* name, int flags) {
    if (!name || *name != '/') {
        errno = EINVAL;
        return -1;
    }
    int dir = base;
    const char* word = name + 1;
    for (;;) {
        const char* slash = strchr(word, '/');
        const auto n = slash ? size_t(slash - word) : strlen(word);
        if (!n || n > TU_NAME_MAX || (word[0] == '.' && (n == 1 || (n == 2 && word[1] == '.')))) {
            if (dir != base)
                close(dir);
            errno = EINVAL;
            return -1;
        }
        char part[TU_NAME_MAX + 1];
        memcpy(part, word, n);
        part[n] = 0;
        const auto next =
            openat(dir, part, (slash ? O_DIRECTORY | O_RDONLY : flags) | O_CLOEXEC | O_NOFOLLOW);
        const int error = errno;
        if (dir != base)
            close(dir);
        if (next < 0 || !slash) {
            errno = error;
            return next;
        }
        word = slash + 1;
        dir = next;
    }
}

// Package lists are sorted, so adjacent sources usually share a directory.
// Retain that directory for one load only. Both the directory and the final
// component still undergo the exact same no-follow walk as a cold lookup.
struct CatalogDirectory {
    int root;
    int parent = -1;
    char* prefix = nullptr;
    size_t length = 0;

    void clear() {
        if (parent >= 0)
            close(parent);
        parent = -1;
        free(prefix);
        prefix = nullptr;
    }

    ~CatalogDirectory() {
        clear();
    }

    int source(const char* name, int flags) {
        const auto* leaf = strrchr(name, '/');
        if (!leaf || leaf == name)
            return beneath(root, name, flags);
        const size_t bytes = leaf - name;
        if (parent < 0 || length != bytes || memcmp(prefix, name, bytes)) {
            clear();
            prefix = strndup(name, bytes);
            if (!prefix)
                return -1;
            length = bytes;
            parent = beneath(root, prefix, O_RDONLY | O_DIRECTORY);
            if (parent < 0)
                return -1;
        }
        return beneath(parent, leaf, flags);
    }
};

struct Catalog {
    tunix_worker_library* items = nullptr;
    size_t size = 0, capacity = 0;

    int append(const char* name, int source, bool program) {
        if (source < 0)
            return failure(name);
        if (size == capacity) {
            if (capacity > SIZE_MAX / 2) {
                errno = EOVERFLOW;
                return failure("catalog");
            }
            capacity = capacity ? capacity * 2 : 8;
            auto* next =
                static_cast<tunix_worker_library*>(reallocarray(items, capacity, sizeof(*items)));
            if (!next)
                return failure("catalog");
            items = next;
        }
        auto* copy = strdup(name);
        if (!copy)
            return failure("catalog");
        items[size++] = {copy, source, program ? TU_WORKER_LINUX_PROGRAM : 0u};
        return 0;
    }

    // One manifest per installed package. No PATH search, environment
    // substitution, globs, shebangs or automatic execution of writable data.
    int load(tunix_worker& worker, const char* program) {
        const auto root = worker.mounts;
        CatalogDirectory cache{root};
        const auto manifests = beneath(root, "/etc/linux-run.d", O_RDONLY | O_DIRECTORY);
        DIR* dir = manifests < 0 ? nullptr : fdopendir(manifests);
        if (!dir)
            return failure("/etc/linux-run.d");
        for (;;) {
            errno = 0;
            auto* row = readdir(dir);
            if (!row) {
                if (errno)
                    return failure("read catalog");
                break;
            }
            const auto* suffix = strrchr(row->d_name, '.');
            if (!suffix || strcmp(suffix, ".list"))
                continue;
            const int fd = openat(manifests, row->d_name, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
            auto* list = fd < 0 ? nullptr : fdopen(fd, "r");
            if (!list)
                return failure(row->d_name);
            char* line = nullptr;
            size_t bytes = 0;
            for (;;) {
                const auto count = getline(&line, &bytes, list);
                if (count < 0) {
                    if (!feof(list))
                        return failure(row->d_name);
                    break;
                }
                const bool command = !strncmp(line, "exec ", 5);
                if ((!command && strncmp(line, "dso ", 4)) || line[count - 1] != '\n' ||
                    strlen(line) != size_t(count)) {
                    errno = EINVAL;
                    return failure(row->d_name);
                }
                line[count - 1] = 0;
                auto* name = line + (command ? 5 : 4);
                if (command && !strcmp(name, program)) {
                    if (worker.executable >= 0) {
                        errno = EEXIST;
                        return failure(name);
                    }
                    worker.executable = cache.source(name, O_EXEC);
                    if (worker.executable < 0)
                        return failure(name);
                } else if (!command || (worker.allowed & TU_ALLOW_EXEC)) {
                    const int flags = command ? O_EXEC : O_RDONLY | O_TUNIX_IMAGE_SOURCE;
                    if (int error = append(name, cache.source(name, flags), command))
                        return error;
                }
            }
            free(line);
            fclose(list);
        }
        closedir(dir);
        if (worker.executable < 0) {
            errno = ENOENT;
            return failure(program);
        }
        constexpr char ld[] = "/lib64/ld-linux-x86-64.so.2";
        worker.interpreter = beneath(root, ld, O_EXEC);
        return worker.interpreter < 0 ? failure(ld) : 0;
    }

    void release() {
        for (size_t i = 0; i < size; ++i) {
            close(items[i].source);
            free(const_cast<char*>(items[i].path));
        }
        free(items);
    }
};
}

// No special authority. A broker with resource policy can also supply
// this request to tunix_worker_spawn_limited. Until launch succeeds this
// short-lived supervisor owns every staged FD, including on a fatal error.
int main(int argc, char** argv) {
    if (argc == 3 && (!strcmp(argv[1], "--approve") || !strcmp(argv[1], "--withdraw")))
        return publish(argv[1], argv[2]);
    tunix_linux_worker launch{};
    auto& request = launch.base;
    request.size = sizeof(launch);
    request.version = TU_CONFINEMENT_VERSION;
    request.executable = request.interpreter = request.mounts = -1;
    request.flags = TU_WORKER_LINUX_X86_64;

    // Inspect stdio before opening anything. A missing standard descriptor
    // must never cause a subsequently opened library to be delegated instead.
    tunix_worker_fd descriptors[4];
    for (int fd = 0; fd < 3; ++fd) {
        uint64_t rights;
        if (tunix_fd_rights_get(fd, &rights)) {
            if (errno == EBADF)
                continue;
            return failure("standard descriptor");
        }
        const uint64_t wanted = fd == 0 ? TU_RIGHT_READ : TU_RIGHT_WRITE;
        if ((rights & (TU_RIGHT_TRANSFER | wanted)) != (TU_RIGHT_TRANSFER | wanted))
            continue;
        const auto observe = TU_RIGHT_STAT | TU_RIGHT_POLL | TU_RIGHT_IOCTL;
        descriptors[request.descriptor_count++] = {fd, fd, wanted | (rights & observe)};
    }
    request.descriptors = descriptors;
    Catalog catalog;
    auto* views = static_cast<tunix_worker_directory*>(
        calloc(size_t(argc) / 3 + 2, sizeof(tunix_worker_directory)));
    if (!views)
        return failure("directories");
    launch.directories = views;
    char* argv0 = nullptr;
    bool compat = false;
    bool wayland = false;
    bool session_bus = false;
    bool direct = true, external = false, writable_work = false, writable_tmp = false;
    constexpr char installed[] = "/" TU_LINUX_RUNTIME;
    const char* runtime = nullptr;
    bool standalone = false;
    bool private_tmp = true;
    int i = 1;
    while (i < argc && argv[i][0] == '-') {
        const auto* option = argv[i++];
        if (!strcmp(option, "--"))
            break;
        if (!strcmp(option, "--installed") || !strcmp(option, "--runtime") ||
            !strcmp(option, "--standalone") || !strcmp(option, "--interpreter")) {
            if (runtime || standalone)
                return usage();
            if (!strcmp(option, "--installed"))
                runtime = installed;
            else if (!strcmp(option, "--standalone"))
                standalone = true;
            else if (i == argc)
                return usage();
            else if (!strcmp(option, "--runtime"))
                runtime = argv[i++];
            else {
                standalone = true;
                const auto* path = argv[i++];
                request.interpreter = open(path, O_EXEC | O_CLOEXEC);
                if (request.interpreter < 0)
                    return failure(path);
            }
        } else if (!strcmp(option, "--session-bus")) {
            session_bus = true;
        } else if (!strcmp(option, "--render")) {
            // A render client receives a shared command lane and exchanges
            // fenced buffer descriptions. It never inherits the driver's scope.
            request.allowed |= TU_ALLOW_RENDER | TU_ALLOW_SEND_FDS | TU_ALLOW_RECEIVE_FDS;
        } else if (!strcmp(option, "--wayland")) {
            wayland = true;
        } else if (!strcmp(option, "--no-tmp")) {
            private_tmp = false;
        } else if (!strcmp(option, "--external")) {
            external = true;
        } else if (!strcmp(option, "--no-direct")) {
            direct = false;
        } else if (!strcmp(option, "--library")) {
            if (i + 1 >= argc || argv[i][0] != '/')
                return usage();
            const auto* name = argv[i++];
            const auto* path = argv[i++];
            if (int error = catalog.append(
                    name, open(path, O_RDONLY | O_TUNIX_IMAGE_SOURCE | O_CLOEXEC), false))
                return error;
        } else if (!strcmp(option, "--read-only") || !strcmp(option, "--read-write")) {
            if (i + 1 >= argc || argv[i + 1][0] != '/')
                return usage();
            auto& view = views[launch.directory_count++];
            const auto* path = argv[i++];
            view.source = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
            if (view.source < 0)
                return failure(path);
            view.target = argv[i++];
            if (!strcmp(view.target, "/tmp"))
                private_tmp = false;
            if (!strcmp(option, "--read-write")) {
                writable_work |= !strcmp(view.target, "/work");
                writable_tmp |= !strcmp(view.target, "/tmp");
                request.allowed |= TU_ALLOW_MUTATE_PATHS;
                view.flags = TU_WORKER_WRITABLE;
            }
        } else if (!strcmp(option, "--argv0")) {
            if (i == argc || !*argv[i] || argv0)
                return usage();
            argv0 = argv[i++];
        } else if (!strcmp(option, "--cwd")) {
            if (i == argc || argv[i][0] != '/' || launch.working_directory)
                return usage();
            launch.working_directory = argv[i++];
        } else if (!strcmp(option, "--qualified")) {
            request.flags |= TU_WORKER_LINUX_QUALIFIED;
        } else if (!strcmp(option, "--children")) {
            request.allowed |= TU_ALLOW_CHILDREN | TU_ALLOW_SIGNAL_CHILDREN | TU_ALLOW_EXEC;
        } else if (!strcmp(option, "--dns")) {
            request.allowed |= TU_ALLOW_RESOLVE;
        } else if (!strcmp(option, "--network")) {
            request.allowed |= TU_ALLOW_NETWORK | TU_ALLOW_RESOLVE;
        } else if (!strcmp(option, "--compat")) {
            compat = true;
        } else if (!strcmp(option, "--tty")) {
            request.flags |= TU_WORKER_LINUX_TERMINAL;
        } else if (!strcmp(option, "--local")) {
            request.allowed |= TU_ALLOW_LOCAL_NAMES;
        } else if (!strcmp(option, "--fd-passing")) {
            request.allowed |= TU_ALLOW_SEND_FDS | TU_ALLOW_RECEIVE_FDS;
        } else if (!strcmp(option, "--ipc")) {
            request.allowed |= TU_ALLOW_NAMED_IPC;
        } else {
            return usage();
        }
    }
    if (i == argc || (standalone && (launch.working_directory || external)) ||
        (external && (request.flags & TU_WORKER_LINUX_QUALIFIED)))
        return usage();
    // Defer the default until all options are known. A custom runtime or
    // standalone program must work even when /linux is absent.
    if (!standalone) {
        if (!runtime)
            runtime = installed;
        request.mounts = open(runtime, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (request.mounts < 0)
            return failure(runtime);
        request.flags |= TU_WORKER_ROOT_FD | TU_WORKER_LINUX_DEVICES;
        request.allowed |= TU_ALLOW_PATHS;
    }
    tunix_worker_socket bus{};
    if (session_bus) {
        // Only a single local address. Never forward autolaunch, abstract,
        // percent-escaped or fallback addresses through a host environment.
        const auto* address = getenv("DBUS_SESSION_BUS_ADDRESS");
        constexpr char prefix[] = "unix:path=";
        if (!address || strncmp(address, prefix, sizeof(prefix) - 1))
            return usage();
        address += sizeof(prefix) - 1;
        const auto bytes = strcspn(address, ",;%");
        if (address[0] != '/' ||
            (address[bytes] &&
             (strncmp(address + bytes, ",guid=", 6) || strlen(address + bytes + 6) != 32 ||
              strspn(address + bytes + 6, "0123456789abcdefABCDEF") != 32)))
            return usage();
        bus.target = "/run/bus";
        bus.source = strndup(address, bytes);
        if (!bus.source)
            return failure("session bus");
        launch.sockets = &bus;
        launch.socket_count = 1;
        request.allowed |= TU_ALLOW_SEND_FDS | TU_ALLOW_RECEIVE_FDS;
    }
    int display = -1;
    if (wayland) {
        if ((display = display_connection()) < 0)
            return failure("Wayland connection");
        // wl_shm sends memory FDs. Keymaps and clipboard transfers also
        // use ancillary data. Stdio never has TU_RIGHT_TRANSFER.
        constexpr uint64_t rights = TU_RIGHT_READ | TU_RIGHT_WRITE | TU_RIGHT_POLL |
                                    TU_RIGHT_SETFL | TU_RIGHT_STAT | TU_RIGHT_TRANSFER;
        descriptors[request.descriptor_count++] = {display, 3, rights};
        request.allowed |= TU_ALLOW_SEND_FDS | TU_ALLOW_RECEIVE_FDS;
    }
    if (compat) {
        // Project only the supervisor's visible read-only directories.
        // This does not create a view or confer a provider directory.
        const char* paths[]{"/proc", "/sys"};
        for (auto path : paths) {
            auto& view = views[launch.directory_count++];
            view.source = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
            if (view.source < 0)
                return failure(path);
            view.target = !strcmp(path, "/proc") ? "/run/compat/proc" : "/sys";
            view.flags = TU_WORKER_COMPAT_VIEW;
        }
    }
    if (request.mounts >= 0) {
        // Explicitly opt into one extra main image. Only the descriptor
        // crosses the boundary. The worker never sees the containing host
        // directory or gains a general exec-by-path capability.
        char* alias = nullptr;
        if (external) {
            const char* leaf = strrchr(argv[i], '/');
            leaf = leaf ? leaf + 1 : argv[i];
            if (!*leaf || !strcmp(leaf, ".") || !strcmp(leaf, ".."))
                return usage();
            constexpr char prefix[] = "/app/";
            alias = static_cast<char*>(malloc(sizeof(prefix) + strlen(leaf)));
            if (!alias)
                return failure("executable name");
            memcpy(alias, prefix, sizeof(prefix) - 1);
            strcpy(alias + sizeof(prefix) - 1, leaf);
            request.executable = open(argv[i], O_EXEC | O_CLOEXEC);
            if (request.executable < 0)
                return failure(argv[i]);
            argv[i] = alias;
        }
        launch.program = argv[i];
        if (int error = catalog.load(request, launch.program))
            return error;
    } else {
        if (launch.directory_count || (request.allowed & TU_ALLOW_EXEC) ||
            (catalog.size && request.interpreter < 0))
            return usage();
        request.executable = open(argv[i], O_EXEC | O_CLOEXEC);
        if (request.executable < 0)
            return failure(argv[i]);
    }
    if (request.flags & TU_WORKER_LINUX_QUALIFIED) {
        if (request.allowed != TU_ALLOW_PATHS || launch.directory_count || !catalog.size)
            return usage();
        for (size_t n = 0; n < request.descriptor_count; ++n)
            descriptors[n].rights &= ~uint64_t(TU_RIGHT_IOCTL);
        qsort(catalog.items, catalog.size, sizeof(*catalog.items),
              [](const void* a, const void* b) {
                  return strcmp(static_cast<const tunix_worker_library*>(a)->path,
                                static_cast<const tunix_worker_library*>(b)->path);
              });
    }
    if (request.mounts >= 0 && private_tmp) {
        request.flags |= TU_WORKER_LINUX_SCRATCH;
        request.allowed |= TU_ALLOW_MUTATE_PATHS;
        writable_tmp = true;
    }
    request.libraries = catalog.items;
    request.library_count = catalog.size;
    // An argv alias can select a venv or multicall applet. It must never
    // select the executable, supply AT_EXECFN, or participate in approval.
    const char* program = argv[i];
    if (argv0)
        argv[i] = argv0;
    request.argv = argv + i;
    char cet[] = "GLIBC_TUNABLES=glibc.cpu.hwcaps=SHSTK:glibc.cpu.x86_shstk=on";
    char search[] = "LD_LIBRARY_PATH=/lib:/usr/lib";
    char locale[] = "LANG=C.UTF-8";
    char path[] = "PATH=/usr/bin";
    char home[] = "HOME=/work";
    char work[] = "TMPDIR=/work";
    char scratch[] = "TMPDIR=/tmp";
    char preload[] = "LD_PRELOAD=/lib/libtunix-transport.so.1";
    char* transport = nullptr;
    if (direct && request.mounts >= 0)
        for (size_t n = 0; n < catalog.size; ++n)
            if (!strcmp(catalog.items[n].path, "/lib/libtunix-transport.so.1"))
                transport = preload;
    char bus_address[] = "DBUS_SESSION_BUS_ADDRESS=unix:path=/run/bus";
    char connection[] = "WAYLAND_SOCKET=3";
    char session[] = "XDG_SESSION_TYPE=wayland";
    char gdk[] = "GDK_BACKEND=wayland";
    char qt[] = "QT_QPA_PLATFORM=wayland";
    char plugins[] = "QT_PLUGIN_PATH=/usr/lib/qt6/plugins";
    char gsettings[] = "GSETTINGS_BACKEND=memory";
    char term[sizeof("TERM=xterm-256color")]{};
    const bool tty = request.flags & TU_WORKER_LINUX_TERMINAL;
    if (tty) {
        const auto* name = getenv("TERM");
        if (!name ||
            (strcmp(name, "xterm-256color") && strcmp(name, "xterm") && strcmp(name, "vt100")))
            name = "dumb";
        snprintf(term, sizeof(term), "TERM=%s", name);
    }
    char* environment[]{cet,
                        search,
                        locale,
                        path,
                        home,
                        tty ? term : nullptr,
                        writable_work && !writable_tmp ? work : scratch,
                        transport,
                        session_bus ? bus_address : nullptr,
                        wayland ? connection : nullptr,
                        wayland ? session : nullptr,
                        wayland ? gdk : nullptr,
                        wayland ? qt : nullptr,
                        wayland ? plugins : nullptr,
                        wayland ? gsettings : nullptr,
                        nullptr};
    size_t count = 0;
    for (auto entry : environment)
        if (entry)
            environment[count++] = entry;
    environment[count] = nullptr;
    request.environment = environment;

    termios saved{};
    if (tty && tcgetattr(0, &saved))
        return failure("PTY attributes");
    const auto pid = tunix_worker_spawn(&request);
    if (pid < 0)
        return failure(program);
    if (display >= 0)
        close(display);
    close(request.executable);
    if (request.interpreter >= 0)
        close(request.interpreter);
    if (request.mounts >= 0)
        close(request.mounts);
    for (size_t n = 0; n < launch.directory_count; ++n)
        close(views[n].source);
    free(views);
    catalog.release();

    int status;
    while (waitpid(pid, &status, 0) < 0)
        if (errno != EINTR)
            return failure("waitpid");
    // Restore echo even after an abnormal exit from a line editor.
    if (tty && tcsetattr(0, TCSANOW, &saved))
        return failure("restore PTY");
    return WIFSIGNALED(status) ? 128 + WTERMSIG(status) : WEXITSTATUS(status);
}
