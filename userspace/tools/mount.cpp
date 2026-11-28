#include <tunix/mount.h>
#include <tunix/fstab.hpp>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/statvfs.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <tunix/power.h>

namespace {
using namespace tunix::fstab;

struct TableFile {
    char* text = nullptr;
    Table* table = nullptr;

    ~TableFile() {
        free(table);
        free(text);
    }

    bool load(const char* path, bool optional) {
        const int fd = open(path, O_RDONLY);
        if (fd < 0)
            return optional && errno == ENOENT;
        return read_fd(fd, path);
    }

    bool read_fd(int fd, const char* path) {
        constexpr size_t limit = 65536;
        text = static_cast<char*>(malloc(limit + 1));
        table = static_cast<Table*>(calloc(1, sizeof(Table)));
        if (!text || !table) {
            close(fd);
            errno = ENOMEM;
            return false;
        }
        size_t used = 0;
        for (;;) {
            char overflow;
            const auto count =
                read(fd, used < limit ? text + used : &overflow, used < limit ? limit - used : 1);
            if (count < 0) {
                if (errno == EINTR)
                    continue;
                const int error = errno;
                close(fd);
                errno = error;
                return false;
            }
            if (!count)
                break;
            if (used == limit) {
                close(fd);
                errno = E2BIG;
                return false;
            }
            used += size_t(count);
        }
        close(fd);
        text[used] = 0;
        if (memchr(text, 0, used) || !parse(text, *table)) {
            fprintf(stderr, "%s:%u: invalid fstab entry/options\n", path, table->error_line);
            errno = EINVAL;
            return false;
        }
        return true;
    }
};

tunix_mount_request request(unsigned operation, int handle = -1) {
    tunix_mount_request value{};
    value.version = TU_MOUNT_VERSION;
    value.bytes = sizeof(value);
    value.operation = operation;
    value.handle = handle;
    return value;
}

bool copy(char* out, size_t bytes, const char* value) {
    if (strlen(value) >= bytes) {
        errno = ENAMETOOLONG;
        return false;
    }
    strcpy(out, value);
    return true;
}

bool target(char* out, size_t bytes, const char* value) {
    if (*value == '/')
        return copy(out, bytes, value);
    char* absolute = realpath(value, nullptr);
    if (!absolute)
        return false;
    const bool result = copy(out, bytes, absolute);
    free(absolute);
    return result;
}

int authority() {
    auto open = request(TU_MOUNT_OPEN);
    open.rights = TU_MOUNT_ATTACH | TU_MOUNT_DETACH;
    open.allowed_options = TU_MOUNT_OPTIONS;
    strcpy(open.target, "/");
    return tunix_mount_control(&open);
}

int apply(int handle, const Row& row, bool check = false) {
    auto add = request(check ? TU_MOUNT_CHECK : TU_MOUNT_ADD, handle);
    add.options = row.flags;
    if (check)
        add.allowed_options = row.specified;
    if (!copy(add.source, sizeof(add.source), row.source) ||
        !copy(add.type, sizeof(add.type), row.type) ||
        !target(add.target, sizeof(add.target), row.target))
        return -1;
    return tunix_mount_control(&add);
}

// The kernel claims one offline partition and keeps its extent leased until
// the last checker FD closes. The helper never needs a discovery or layout grant.
int check_offline(const Row& row, bool root = false) {
    auto open = request(TU_MOUNT_BOOT_CHECK_FD);
    if (root)
        strcpy(open.target, "/");
    if (!copy(open.source, sizeof(open.source), row.source))
        return -1;
    const int fd = tunix_mount_control(&open);
    if (fd < 0)
        return -1;
    const bool ext2 = !strcmp(row.type, "ext2");
    const char* checker = root   ? "/sbin/boot-e2fsck"
                          : ext2 ? "/recovery/sbin/boot-e2fsck"
                                 : "/recovery/sbin/boot-fsck.fat";
    char devfd[32];
    snprintf(devfd, sizeof(devfd), "/dev/fd/%d", fd);
    dprintf(STDERR_FILENO, "fsck: pass %u checking %s (%s)\n", row.pass, row.source, row.target);
    // Boot's terminal service is not running yet. Relay the checker's stdout
    // and stderr through PID 1's boot console, including loader diagnostics.
    int output[2];
    if (pipe2(output, O_CLOEXEC)) {
        const int saved = errno;
        close(fd);
        errno = saved;
        return -1;
    }
    const pid_t pid = fork();
    if (!pid) {
        if (dup2(output[1], STDOUT_FILENO) < 0 || dup2(output[1], STDERR_FILENO) < 0)
            _exit(8);
        close(output[0]);
        close(output[1]);
        if (fcntl(fd, F_SETFD, 0) != -1)
            execl(checker, checker, ext2 ? "-p" : "-a", devfd, (char*)nullptr);
        perror(checker);
        _exit(8);
    }
    const int saved = errno;
    close(fd);
    close(output[1]);
    if (pid < 0) {
        close(output[0]);
        errno = saved;
        return -1;
    }
    char buffer[512];
    for (;;) {
        const ssize_t bytes = read(output[0], buffer, sizeof(buffer));
        if (bytes < 0 && errno == EINTR)
            continue;
        if (bytes <= 0)
            break;
        for (ssize_t sent = 0; sent < bytes;) {
            const ssize_t count = write(STDERR_FILENO, buffer + sent, bytes - sent);
            if (count < 0 && errno == EINTR)
                continue;
            if (count <= 0)
                break;
            sent += count;
        }
    }
    close(output[0]);
    int status;
    while (waitpid(pid, &status, 0) < 0)
        if (errno != EINTR)
            return -1;
    if (WIFEXITED(status)) {
        const int code = WEXITSTATUS(status);
        if (code < 2) {
            dprintf(STDERR_FILENO, "fsck: %s %s\n", row.source, code ? "repaired" : "clean");
            return 0;
        }
        if (ext2 && (code == 2 || code == 3)) {
            fprintf(stderr, "fsck: %s requires reboot after repair\n", row.source);
            tunix_power(TU_POWER_REBOOT);
        }
        fprintf(stderr, "fsck: %s exited with status %d\n", checker, code);
    }
    errno = EIO;
    return -1;
}

int snapshot() {
    auto get = request(TU_MOUNT_SNAPSHOT);
    return tunix_mount_control(&get);
}

// Read a complete fixed row even if a future snapshot backend returns short IO.
int next(int fd, tunix_mount_record& row) {
    size_t used = 0;
    while (used < sizeof(row)) {
        const auto bytes = read(fd, reinterpret_cast<char*>(&row) + used, sizeof(row) - used);
        if (bytes < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (!bytes) {
            if (!used)
                return 0;
            errno = EIO;
            return -1;
        }
        used += size_t(bytes);
    }
    return 1;
}

void flags(unsigned value) {
    printf("%s,%s,%s,%s", value & TU_MOUNT_RO ? "ro" : "rw",
           value & TU_MOUNT_NOSUID ? "nosuid" : "suid", value & TU_MOUNT_NOEXEC ? "noexec" : "exec",
           value & TU_MOUNT_NODEV ? "nodev" : "dev");
}

int list() {
    const int fd = snapshot();
    if (fd < 0) {
        perror("mount snapshot");
        return 1;
    }
    tunix_mount_record row;
    int status;
    while ((status = next(fd, row)) > 0) {
        printf("%s on %s type %s (", row.source, row.target, row.type);
        flags(row.options);
        puts(")");
    }
    close(fd);
    if (status < 0) {
        perror("mount snapshot read");
        return 1;
    }
    return 0;
}
}

// Only the locator comes from the boot profile. Read policy without mounting
// the candidate; the checker executes entirely from the embedded image.
int activate_fstab_root() {
    auto get = request(TU_MOUNT_BOOT_FSTAB);
    strcpy(get.target, "/");
    TableFile file;
    const int fd = tunix_mount_control(&get);
    if (fd < 0 || !file.read_fd(fd, "boot /etc/fstab"))
        return -1;
    auto activate = request(TU_MOUNT_BOOT_ACTIVATE);
    strcpy(activate.target, "/");
    for (unsigned i = 0; i < file.table->count; ++i) {
        const auto& row = file.table->rows[i];
        if (strcmp(row.target, "/"))
            continue;
        if (!row.automatic || strcmp(row.type, "ext2")) {
            errno = EINVAL;
            return -1;
        }
        if (!copy(activate.source, sizeof(activate.source), row.source) ||
            (row.pass && check_offline(row, true)))
            return -1;
        activate.options = row.flags;
        break;
    }
    return tunix_mount_control(&activate);
}

// Init and mount -a share the same preflight/parser and ordered application.
// Required failures are reported; already successful mounts are never rolled
// back or replayed. Boot callers decide whether to enter recovery afterward.
int mount_fstab(bool boot) {
    TableFile file;
    if (!file.load("/etc/fstab", boot)) {
        perror("/etc/fstab");
        return 1;
    }
    if (!file.table || !file.table->count)
        return 0;
    const int handle = authority();
    if (handle < 0) {
        perror("mount authority");
        return 1;
    }
    int failed = 0;
    bool skip[capacity]{};
    if (boot) {
        // Check the running root identity before allowing repairs on any disk.
        // A mistaken root selector must never hand an unrelated volume to fsck.
        for (unsigned i = 0; i < file.table->count; ++i) {
            const auto& row = file.table->rows[i];
            if (!row.automatic || strcmp(row.target, "/"))
                continue;
            skip[i] = true;
            if (apply(handle, row, true)) {
                perror("fstab root");
                if (row.required) {
                    close(handle);
                    return 1;
                }
            }
        }
        // Stable pass order even if fstab is unsorted. Do not allocate or
        // iterate up to an administrator-supplied (potentially huge) pass.
        unsigned previous = 0;
        for (;;) {
            unsigned pass = 0;
            for (unsigned i = 0; i < file.table->count; ++i) {
                const auto& row = file.table->rows[i];
                if (!skip[i] && row.automatic && row.pass > previous && (!pass || row.pass < pass))
                    pass = row.pass;
            }
            if (!pass)
                break;
            for (unsigned i = 0; i < file.table->count; ++i) {
                const auto& row = file.table->rows[i];
                if (skip[i] || !row.automatic || row.pass != pass)
                    continue;
                if (check_offline(row)) {
                    fprintf(stderr, "fsck: %s on %s: %s%s\n", row.source, row.target,
                            strerror(errno), row.required ? "" : " (nofail)");
                    skip[i] = true;
                    failed |= row.required;
                }
            }
            previous = pass;
        }
    }
    for (unsigned i = 0; i < file.table->count; ++i) {
        const auto& row = file.table->rows[i];
        if (!row.automatic || skip[i])
            continue;
        // Root activation has already completed. A root entry checks
        // the actual source/type/explicit policy; it cannot retarget boot root.
        int result = apply(handle, row, true);
        if (result && strcmp(row.target, "/") && errno == EXDEV)
            result = apply(handle, row);
        if (result) {
            fprintf(stderr, "mount: %s on %s: %s%s\n", row.source, row.target, strerror(errno),
                    row.required ? "" : " (nofail)");
            failed |= row.required;
        }
    }
    close(handle);
    return failed;
}

int mount_main(int argc, char** argv) {
    const char* name = strrchr(argv[0], '/');
    name = name ? name + 1 : argv[0];
    const bool remove = !strcmp(name, "umount");
    const char *type = nullptr, *options_text = nullptr, *operands[2]{};
    unsigned count = 0;
    bool all = false;
    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "-a") && !remove)
            all = true;
        else if ((!strcmp(argv[i], "-t") || !strcmp(argv[i], "-o")) && !remove && i + 1 < argc) {
            if (argv[i][1] == 't')
                type = argv[++i];
            else
                options_text = argv[++i];
        } else if (argv[i][0] == '-' || count == (remove ? 1u : 2u))
            goto usage;
        else
            operands[count++] = argv[i];
    }
    if (all) {
        if (count || type || options_text)
            goto usage;
        return mount_fstab(false);
    }
    if (!count) {
        if (remove || type || options_text)
            goto usage;
        return list();
    }
    if (remove) {
        const int handle = authority();
        if (handle < 0) {
            perror("umount authority");
            return 1;
        }
        auto detach = request(TU_MOUNT_REMOVE, handle);
        int status = target(detach.target, sizeof(detach.target), operands[0])
                         ? tunix_mount_control(&detach)
                         : -1;
        const int error = errno;
        close(handle);
        errno = error;
        if (status) {
            perror(operands[0]);
            return 1;
        }
        return 0;
    }
    {
        TableFile file;
        Row row{};
        if (count == 1) {
            if (!file.load("/etc/fstab", false)) {
                perror("/etc/fstab");
                return 1;
            }
            bool found = false;
            for (unsigned i = 0; i < file.table->count; ++i)
                if (!strcmp(file.table->rows[i].target, operands[0])) {
                    row = file.table->rows[i];
                    found = true;
                    break;
                }
            if (!found) {
                fprintf(stderr, "mount: no fstab entry for %s\n", operands[0]);
                return 1;
            }
        } else {
            if (!type)
                goto usage;
            row.source = const_cast<char*>(operands[0]);
            row.target = const_cast<char*>(operands[1]);
            row.type = const_cast<char*>(type);
        }
        if (type)
            row.type = const_cast<char*>(type);
        char* option_copy = options_text ? strdup(options_text) : nullptr;
        if (options_text && !option_copy) {
            perror("mount options");
            return 1;
        }
        if (option_copy &&
            !options(option_copy, row.flags, row.specified, row.automatic, row.required)) {
            free(option_copy);
            fprintf(stderr, "mount: unsupported/malformed options\n");
            return 1;
        }
        free(option_copy);
        const int handle = authority();
        if (handle < 0) {
            perror("mount authority");
            return 1;
        }
        const int status = apply(handle, row, !strcmp(row.target, "/"));
        const int error = errno;
        close(handle);
        errno = error;
        if (status) {
            perror(row.target);
            return 1;
        }
        return 0;
    }
usage:
    fputs(
        remove
            ? "usage: umount TARGET\n"
            : "usage: mount [-a] | [-t TYPE] [-o OPTIONS] TARGET | -t TYPE [-o OPTIONS] SOURCE TARGET\n",
        stderr);
    return 2;
}

namespace {
void quantity(uint64_t value, uint64_t unit, bool human, uint64_t scale) {
    // Media geometry bounds multiplication; saturate unavailable/overflow counts
    // explicitly rather than wrapping an apparently small filesystem statistic.
    if (value == UINT64_MAX || (unit && value > UINT64_MAX / unit)) {
        printf("%12s", "-");
        return;
    }
    value *= unit;
    if (!human) {
        printf("%12llu", (unsigned long long)(value / scale + (value % scale != 0)));
        return;
    }
    const char* suffix[] = {"B", "K", "M", "G", "T", "P", "E"};
    unsigned n = 0;
    uint64_t remainder = 0;
    while (value >= 1024 && n < 6) {
        remainder = value % 1024;
        value /= 1024;
        ++n;
    }
    if (n && value < 10)
        printf("%10llu.%llu%s", (unsigned long long)value,
               (unsigned long long)(remainder * 10 / 1024), suffix[n]);
    else
        printf("%11llu%s", (unsigned long long)value, suffix[n]);
}

void display(const tunix_mount_record& row, const struct statvfs* stats, bool human, uint64_t scale,
             bool inodes, bool type) {
    printf("%-16s", row.source);
    if (type)
        printf(" %-8s", row.type);
    if (!stats)
        printf("%12s%12s%12s %4s", "-", "-", "-", "-");
    else {
        const auto total = inodes ? stats->f_files : stats->f_blocks;
        const auto free = inodes ? stats->f_ffree : stats->f_bfree;
        const auto available = inodes ? stats->f_favail : stats->f_bavail;
        const auto unit = inodes ? 1 : stats->f_frsize;
        const auto used = total == UINT64_MAX || free == UINT64_MAX ? UINT64_MAX
                          : total >= free                           ? total - free
                                                                    : 0;
        quantity(total, unit, human && !inodes, inodes ? 1 : scale);
        quantity(used, unit, human && !inodes, inodes ? 1 : scale);
        quantity(available, unit, human && !inodes, inodes ? 1 : scale);
        if (total == UINT64_MAX || free == UINT64_MAX || available == UINT64_MAX ||
            used > UINT64_MAX / 100 || available > UINT64_MAX - used)
            printf(" %4s", "-");
        else {
            const auto denominator = used + available;
            const auto percent =
                denominator ? used * 100 / denominator + (used * 100 % denominator != 0) : 0;
            printf(" %3llu%%", (unsigned long long)percent);
        }
    }
    printf(" %s\n", row.target);
}
}

int df_main(int argc, char** argv) {
    bool human = false, inodes = false, type = false, all = false, portable = false,
         explicit_scale = false;
    uint64_t scale = getenv("POSIXLY_CORRECT") ? 512 : 1024;
    int first = 1;
    for (; first < argc && argv[first][0] == '-'; ++first) {
        if (!strcmp(argv[first], "--")) {
            ++first;
            break;
        }
        if (!argv[first][1])
            break;
        for (const char* p = argv[first] + 1; *p; ++p) {
            if (*p == 'h') {
                human = true;
                explicit_scale = true;
            } else if (*p == 'i')
                inodes = true;
            else if (*p == 'T')
                type = true;
            else if (*p == 'k') {
                scale = 1024;
                human = false;
                explicit_scale = true;
            } else if (*p == 'P')
                portable = true;
            else if (*p == 'a')
                all = true;
            else {
                fputs("usage: df [-ahikPT] [PATH...]\n", stderr);
                return 2;
            }
        }
    }
    if (portable && !explicit_scale)
        scale = 512;
    const int fd = snapshot();
    if (fd < 0) {
        perror("df snapshot");
        return 1;
    }
    struct stat extent{};
    if (fstat(fd, &extent)) {
        perror("df snapshot");
        close(fd);
        return 1;
    }
    if (extent.st_size <= 0 || size_t(extent.st_size) % sizeof(tunix_mount_record)) {
        fprintf(stderr, "df: invalid mount snapshot size\n");
        close(fd);
        return 1;
    }
    const auto count = size_t(extent.st_size) / sizeof(tunix_mount_record);
    auto* rows = static_cast<tunix_mount_record*>(malloc(size_t(extent.st_size)));
    if (!rows) {
        close(fd);
        perror("df allocation");
        return 1;
    }
    size_t read_count = 0;
    int status = 0;
    while (read_count < count && (status = next(fd, rows[read_count])) > 0)
        ++read_count;
    close(fd);
    if (read_count != count) {
        free(rows);
        if (status < 0)
            perror("df snapshot read");
        else
            fprintf(stderr, "df: incomplete mount snapshot\n");
        return 1;
    }
    printf("Filesystem      %s %s        Used   Available Use%% Mounted on\n",
           type ? "Type    " : "",
           inodes         ? "      Inodes"
           : human        ? "        Size"
           : scale == 512 ? "  512-blocks"
                          : "  1K-blocks");
    int failed = 0;
    if (first == argc) {
        for (size_t i = 0; i < count; ++i) {
            struct statvfs stats;
            if (!statvfs(rows[i].target, &stats)) {
                if (stats.f_fsid != rows[i].filesystem) {
                    fprintf(stderr, "df: mount changed at %s; retry\n", rows[i].target);
                    failed = 1;
                } else
                    display(rows[i], &stats, human, scale, inodes, type);
            } else if (all && (errno == ENOTSUP || errno == ENOSYS))
                display(rows[i], nullptr, human, scale, inodes, type);
            else if (errno != ENOTSUP && errno != ENOSYS) {
                perror(rows[i].target);
                failed = 1;
            }
        }
    } else
        for (int i = first; i < argc; ++i) {
            struct statvfs stats;
            if (statvfs(argv[i], &stats)) {
                perror(argv[i]);
                failed = 1;
                continue;
            }
            char* path = realpath(argv[i], nullptr);
            const tunix_mount_record* selected = nullptr;
            size_t longest = 0;
            for (size_t j = 0; j < count; ++j) {
                if (rows[j].filesystem != stats.f_fsid)
                    continue;
                const auto length = strlen(rows[j].target);
                if (!selected)
                    selected = &rows[j];
                if (path && length > longest && !strncmp(path, rows[j].target, length) &&
                    (length == 1 || !path[length] || path[length] == '/')) {
                    selected = &rows[j];
                    longest = length;
                }
            }
            tunix_mount_record detached{};
            if (!selected) {
                strcpy(detached.source, "detached");
                copy(detached.target, sizeof(detached.target), argv[i]);
                selected = &detached;
            }
            display(*selected, &stats, human, scale, inodes, type);
            free(path);
        }
    free(rows);
    return failed;
}
