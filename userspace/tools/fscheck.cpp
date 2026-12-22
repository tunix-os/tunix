// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// Unprivileged fsck front end. The signed boot checker and its exclusive
// pre-mount descriptor are deliberately unavailable through this command.
#include "fstab_file.hpp"
#include <sys/wait.h>

namespace {
using namespace tunix::fstab;

constexpr int operational = 8, invalid = 16;

int usage(int status) {
    fputs("usage: fsck [-N] [-t ext2|ext4|vfat] [-afnpyv] TARGET...\n"
          "       fsck -A [-NR] [-t TYPE] [-afnpyv]\n"
          "Use a tunix: partition, fstab mount point or image. -N prints commands.\n",
          status ? stderr : stdout);
    return status;
}

int finish(pid_t pid) {
    int status;
    if (pid < 0) {
        perror("fsck fork");
        return operational;
    }
    while (waitpid(pid, &status, 0) < 0)
        if (errno != EINTR)
            return operational;
    return WIFEXITED(status) ? WEXITSTATUS(status) : operational;
}

const char* checker(const char* type) {
    if (equal(type, "ext2") || equal(type, "ext4"))
        return "/usr/sbin/e2fsck";
    if (equal(type, "fat32") || equal(type, "vfat"))
        return "/usr/sbin/fsck.fat";
    return nullptr;
}

// blkid obtains a read-only lease. Only the selected checker can request a
// writer, and it must validate the format again on its own descriptor.
const char* probe(const char* target) {
    int fds[2];
    if (pipe2(fds, O_CLOEXEC))
        return nullptr;
    const pid_t pid = fork();
    if (!pid) {
        close(fds[0]);
        if (fds[1] != STDOUT_FILENO) {
            if (dup2(fds[1], STDOUT_FILENO) < 0)
                _exit(operational);
            close(fds[1]);
        } else if (fcntl(STDOUT_FILENO, F_SETFD, 0))
            _exit(operational);
        execl("/usr/sbin/blkid", "blkid", "-p", "-s", "TYPE", "-o", "value", target,
              (char*)nullptr);
        perror("blkid");
        _exit(operational);
    }
    close(fds[1]);
    char type[sizeof(tunix_mount_request::type)]{};
    size_t used = 0;
    while (used < sizeof(type)) {
        const auto n = read(fds[0], type + used, sizeof(type) - used);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            break;
        used += n;
    }
    close(fds[0]);
    if (finish(pid) || !used || type[used - 1] != '\n')
        return nullptr;
    type[used - 1] = 0;
    return checker(type);
}

struct Options {
    const char* type = nullptr;
    bool dry = false, all = false, skip_root = false;
    char flags[sizeof("-afnpyv")] = "-";

    int run(const char* source, const Row* row) const {
        const char* kind = type;
        char* device = nullptr;
        if (row) {
            if (type && !equal(checker(type), checker(row->type)))
                return invalid;
            kind = row->type;
            source = row->source;
            // Never interpret text read from fstab as a path or option.
            if (strncmp(source, "tunix:", 6)) {
                if (asprintf(&device, "tunix:%s", source) < 0)
                    return operational;
                source = device;
            }
        }
        const char* program = kind ? checker(kind) : probe(source);
        int result = 0;
        if (!program) {
            fprintf(stderr, "fsck: cannot determine a supported filesystem for %s\n", source);
            result = operational;
        } else if (equal(program, "/usr/sbin/fsck.fat") && strchr(flags, 'f')) {
            // -f on FAT salvages lost clusters. Never interpret the common
            // request for a full scan as a request to modify the volume.
            fprintf(stderr, "fsck: -f is only available on ext2/ext4\n");
            result = invalid;
        } else if (dry) {
            printf("%s %s%s%s\n", program, flags[1] ? flags : "", flags[1] ? " " : "", source);
        } else {
            const pid_t child = fork();
            if (!child) {
                if (flags[1])
                    execl(program, program, flags, source, (char*)nullptr);
                else
                    execl(program, program, source, (char*)nullptr);
                perror(program);
                _exit(operational);
            }
            result = finish(child);
        }
        free(device);
        return result;
    }
};
} // namespace

int fsck_main(int argc, char** argv) {
    Options opt;
    int first = 1;
    for (; first < argc && argv[first][0] == '-'; ++first) {
        if (equal(argv[first], "-t")) {
            if (++first == argc || !checker(argv[first]))
                return usage(invalid);
            opt.type = argv[first];
            continue;
        }
        if (equal(argv[first], "-h") || equal(argv[first], "--help"))
            return usage(0);
        if (!argv[first][1])
            return usage(invalid);
        for (const char* p = argv[first] + 1; *p; ++p) {
            if (*p == 'A')
                opt.all = true;
            else if (*p == 'R')
                opt.skip_root = true;
            else if (*p == 'N')
                opt.dry = true;
            else if (!strchr("afnpyv", *p))
                return usage(invalid);
            else if (!strchr(opt.flags, *p))
                opt.flags[strlen(opt.flags)] = *p;
        }
    }
    const unsigned repairs = unsigned(strpbrk(opt.flags, "ap") != nullptr) +
                             unsigned(strchr(opt.flags, 'n') != nullptr) +
                             unsigned(strchr(opt.flags, 'y') != nullptr);
    if (repairs > 1)
        return usage(invalid);
    const bool all = opt.all || first == argc;
    if ((opt.all && first != argc) || (opt.skip_root && !all))
        return usage(invalid);
    TableFile file;
    if (!file.load("/etc/fstab", !all)) {
        perror("/etc/fstab");
        return operational;
    }
    int exit_code = 0;
    if (all) {
        file.table.check_order([&](const Row& row) {
            if ((!opt.skip_root || !equal(row.target, "/")) &&
                (!opt.type || equal(row.type, opt.type)))
                exit_code |= opt.run(row.source, &row);
            return exit_code < 2;
        });
        return exit_code;
    }
    for (int i = first; i < argc; ++i) {
        if (!*argv[i] || *argv[i] == '-')
            return usage(invalid);
        const Row* match = nullptr;
        for (size_t j = 0; j < file.table.count; ++j) {
            const auto& row = file.table.rows[j];
            if (equal(argv[i], row.target) || equal(argv[i], row.source)) {
                match = &row;
                break;
            }
        }
        exit_code |= opt.run(argv[i], match);
        if (exit_code >= 2)
            break;
    }
    return exit_code;
}
