// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <tunix.h>
#include <tunix/service.h>
#include <stdio.h>

#if TUNIX_SELF_TESTS && TUNIX_BUSYBOX
namespace {
void check(bool value, const char* reason) {
    if (value)
        return;
    printf("userspace: FAILED installed BusyBox %s\n", reason);
    _exit(107);
}
}

extern "C" void busybox_tests() {
    constexpr const char* names[]{
#include <busybox_applets.inc>
    };
    struct stat binary{};
    check(!stat("/bin/busybox", &binary) && (binary.st_mode & 07777) == 0555 &&
              binary.st_nlink == sizeof(names) / sizeof(names[0]),
          "immutable multicall inode");
    for (const auto* name : names) {
        char path[80];
        snprintf(path, sizeof(path), "/bin/%s", name);
        struct stat alias{};
        check(!stat(path, &alias) && alias.st_dev == binary.st_dev &&
                  alias.st_ino == binary.st_ino && alias.st_size == binary.st_size,
              "reviewed alias shares ELF inode");
    }
    const auto child = fork();
    check(child >= 0, "fork");
    if (!child) {
        check(tunix_service_role() == TU_ROLE_NONE && tunix_service_start(TU_ROLE_TERMINAL) == -1 &&
                  errno == EPERM,
              "shell child has no service authority");
        char shell[] = "sh", option[] = "-c";
        char script[] =
            "set -e; test x = x; [ 7 -eq 7 ]; "
            "ls /bin | grep '^busybox$'; "
            "printf 'abc\\n' | cat | sed 's/abc/native-busybox/' | grep '^native-busybox$'; "
            "printf 'pager-redirected\\n' | less | grep '^pager-redirected$'; "
            "env | grep '^PATH=/bin$'; /bin/true; "
            "if /bin/false; then exit 9; fi; "
            "echo busybox-installed-commands";
        char path[] = "PATH=/bin", home[] = "HOME=/", zone[] = "TZ=UTC0";
        char* args[]{shell, option, script, nullptr};
        char* environment[]{path, home, zone, nullptr};
        execve("/bin/sh", args, environment);
        _exit(127);
    }
    int status;
    check(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status),
          "PATH applets, quoting, pipelines and status");
    puts("userspace: native BusyBox installed aliases/commands/authority passed");
}
#endif

#if TUNIX_BUSYBOX && TUNIX_FAT32_WRITE_TEST
extern "C" void busybox_fat32_tests() {
    const auto child = fork();
    if (!child) {
        char shell[] = "sh", option[] = "-c";
        char script[] = "set -eu; mkdir /mnt/busybox; cd /mnt/busybox; "
                        "printf 'alpha\\nbeta\\n' > input; cp input copied; mv copied moved; "
                        "test \"$(cat moved | grep beta | wc -l)\" = 1; "
                        "sed -i 's/beta/gamma/' moved; "
                        "test \"$(tail -n 1 moved)\" = gamma; "
                        "test \"$(head -n 1 moved)\" = alpha; "
                        "touch empty; rm empty; mkdir dir; rmdir dir; "
                        "ls -1 | grep '^moved$'; rm input; "
                        "if chmod 600 moved; then exit 9; fi";
        char path[] = "PATH=/bin";
        char* args[]{shell, option, script, nullptr};
        char* env[]{path, nullptr};
        execve("/bin/sh", args, env);
        _exit(127);
    }
    int status;
    if (child < 0 || waitpid(child, &status, 0) != child || !WIFEXITED(status) ||
        WEXITSTATUS(status)) {
        puts("userspace: FAILED BusyBox FAT32 commands");
        _exit(108);
    }
    // Persist through the normal VFS rather than relying on VM shutdown flush.
    const char* paths[]{"/mnt/busybox/moved", "/mnt/busybox", "/mnt"};
    for (const auto* path : paths) {
        int fd = open(path, O_RDONLY);
        if (fd < 0 || fsync(fd) || close(fd)) {
            puts("userspace: FAILED BusyBox FAT32 sync");
            _exit(108);
        }
    }
    puts("userspace: native BusyBox FAT32 commands/persistence passed");
}
#endif
