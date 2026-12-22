// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

/* Real packaged programs on a writable Tunix root. No target code runs on Linux. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <dirent.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/wait.h>
#include <sys/acl.h>
#include <sys/utsname.h>
#include <tunix/capability.h>
#include "commands.h"

static unsigned checks, executions;
static char output[32768];
static size_t output_bytes;
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        ++checks;                                                                                  \
        if (!(x)) {                                                                                \
            printf("Coreutils failure line=%u errno=%d: %s\n", __LINE__, errno, #x);               \
            fflush(stdout);                                                                        \
            exit(73);                                                                              \
        }                                                                                          \
    } while (0)

/* One pipe carries both outputs to avoid a stderr/stdout drain deadlock. The
 * parent retains bounded diagnostics while draining all bytes through EOF. */
static int execute(const char* const args[], const char* input) {
    int fds[2];
    CHECK(!pipe(fds));
    fflush(stdout);
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        close(fds[0]);
        if (dup2(fds[1], 1) < 0 || dup2(fds[1], 2) < 0)
            _exit(125);
        close(fds[1]);
        if (input) {
            int fd = open(input, O_RDONLY);
            if (fd < 0 || dup2(fd, 0) < 0)
                _exit(125);
            close(fd);
        }
        execv(args[0], (char* const*)args);
        dprintf(2, "exec %s errno=%d\n", args[0], errno);
        _exit(126);
    }
    close(fds[1]);
    output_bytes = 0;
    char chunk[4096];
    for (;;) {
        ssize_t n = read(fds[0], chunk, sizeof(chunk));
        if (n < 0 && errno == EINTR)
            continue;
        CHECK(n >= 0);
        if (!n)
            break;
        size_t available = sizeof(output) - 1 - output_bytes;
        size_t keep = (size_t)n < available ? (size_t)n : available;
        memcpy(output + output_bytes, chunk, keep);
        output_bytes += keep;
    }
    close(fds[0]);
    output[output_bytes] = 0;
    int status;
    CHECK(waitpid(child, &status, 0) == child);
    ++executions;
    if (!WIFEXITED(status)) {
        printf("Coreutils abnormal exit: %s status=%d output=%s\n", args[0], status, output);
        fflush(stdout);
        exit(74);
    }
    return WEXITSTATUS(status);
}

static void expect(const char* const args[], int status, const char* text) {
    int actual = execute(args, NULL);
    if (actual != status || (text && strcmp(output, text))) {
        printf("Coreutils unexpected: %s status=%d expected=%d output=[%s]\n", args[0], actual,
               status, output);
        fflush(stdout);
        exit(75);
    }
    ++checks;
}

#define RUN(name, status, text, ...)                                                               \
    do {                                                                                           \
        const char* const a[] = {"/usr/bin/" name, __VA_ARGS__, NULL};                             \
        expect(a, status, text);                                                                   \
    } while (0)

static void save(const char* path, const void* data, size_t bytes) {
    int fd = open(path, O_CREAT | O_TRUNC | O_WRONLY, 0600);
    CHECK(fd >= 0 && write(fd, data, bytes) == (ssize_t)bytes && !close(fd));
}

static void contents(const char* path, const char* text) {
    int fd = open(path, O_RDONLY);
    char data[256];
    CHECK(fd >= 0);
    ssize_t n = read(fd, data, sizeof(data));
    CHECK(n == (ssize_t)strlen(text) && !memcmp(data, text, (size_t)n) && !close(fd));
}

static void filesystem_query(const char* filesystem) {
    struct statvfs before, after;
    CHECK(!statvfs(".", &before) && before.f_bsize && before.f_frsize == before.f_bsize &&
          before.f_blocks > before.f_bfree && before.f_bavail <= before.f_bfree &&
          before.f_files >= before.f_ffree && !strcmp(before.f_fstypename, filesystem));
    int fd = open(".", O_RDONLY | O_DIRECTORY);
    CHECK(fd >= 0 && !fstatvfs(fd, &after) && after.f_fsid == before.f_fsid &&
          !(after.f_flag & ST_RDONLY));
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        CHECK(!tunix_cap_enter());
        CHECK(statvfs(".", &after) == -1 && errno == EPERM && !fstatvfs(fd, &after));
        CHECK(!tunix_fd_rights_limit(fd, 0));
        CHECK(fstatvfs(fd, &after) == -1 && errno == EPERM);
        _exit(0);
    }
    int status;
    CHECK(waitpid(child, &status, 0) == child && !status && !close(fd));
    char expected[sizeof(before.f_fstypename) + 1];
    snprintf(expected, sizeof(expected), "%s\n", filesystem);
    RUN("stat", 0, expected, "-f", "-c", "%T", ".");
    RUN("stat", 0, "5\n", "-c", "%s", "words");
    puts("Coreutils filesystem observations and scoped FD rights passed");
}

static void directories(void) {
    int fd = open("/usr/bin", O_RDONLY | O_DIRECTORY);
    CHECK(fd >= 0);
    const int flags = fcntl(fd, F_GETFD);
    DIR* directory = fdopendir(fd);
    CHECK(directory && dirfd(directory) == fd && fcntl(fd, F_GETFD) == flags);
    unsigned first = 0, second = 0;
    errno = 0;
    while (readdir(directory))
        ++first;
    CHECK(!errno && first >= sizeof(commands) / sizeof(commands[0]));
    rewinddir(directory);
    CHECK(!errno);
    while (readdir(directory))
        ++second;
    CHECK(first == second && !closedir(directory));
    CHECK(fcntl(fd, F_GETFD) == -1 && errno == EBADF);
    fd = open("words", O_RDONLY);
    CHECK(fd >= 0 && !fdopendir(fd) && errno == ENOTDIR && fcntl(fd, F_GETFD) >= 0 && !close(fd));
    char cwd[256];
    CHECK(getcwd(cwd, sizeof(cwd)) && !strcmp(cwd, "/home/coreutils-test"));
    puts("Coreutils batched directory stream, rewind and ownership passed");
}

static void files(void) {
    RUN("mkdir", 0, "", "-p", "tree/space dir");
    RUN("cp", 0, "", "words", "tree/space dir/original");
    contents("tree/space dir/original", "b\na\nb");
    RUN("ln", 0, "", "tree/space dir/original", "tree/hard");
    struct stat a, b;
    CHECK(!stat("tree/hard", &a) && a.st_nlink == 2);
    RUN("ln", 0, "", "-s", "space dir/original", "tree/soft");
    RUN("readlink", 0, "space dir/original\n", "tree/soft");
    RUN("chmod", 0, "", "640", "tree/hard");
    CHECK(!stat("tree/hard", &a) && (a.st_mode & 0777) == 0640);
    RUN("chown", 0, "", "0:0", "tree/hard");
    RUN("chgrp", 0, "", "0", "tree/hard");
    acl_t acl = acl_from_text("u::rw-,u:1000:r--,g::---,m::r--,o::---");
    CHECK(acl && !acl_set_file("tree/hard", ACL_TYPE_ACCESS, acl) && !acl_free(acl));
    RUN("cp", 0, "", "-p", "tree/hard", "tree/acl-copy");
    acl = acl_get_file("tree/acl-copy", ACL_TYPE_ACCESS);
    CHECK(acl);
    acl_entry_t entry;
    int count = 0, found = 0;
    for (int at = ACL_FIRST_ENTRY; acl_get_entry(acl, at, &entry) > 0; at = ACL_NEXT_ENTRY) {
        acl_tag_t tag;
        CHECK(!acl_get_tag_type(entry, &tag));
        if (tag == ACL_USER) {
            uid_t* qualifier = acl_get_qualifier(entry);
            CHECK(qualifier);
            found |= *qualifier == 1000;
            acl_free(qualifier);
        }
        ++count;
    }
    CHECK(count == 5 && found && !acl_free(acl));
    RUN("mv", 0, "", "tree/acl-copy", "tree/moved");
    RUN("install", 0, "", "-m", "600", "words", "tree/installed");
    CHECK(!stat("tree/installed", &a) && (a.st_mode & 0777) == 0600);
    RUN("touch", 0, "", "-t", "202001020304.05", "tree/installed");
    CHECK(!stat("tree/installed", &a) && a.st_mtime == 1577934245);
    RUN("truncate", 0, "", "-s", "1048576", "tree/installed");
    CHECK(!stat("tree/installed", &a) && a.st_size == 1048576);
    RUN("truncate", 0, "", "-s", "3", "tree/installed");
    CHECK(!stat("tree/installed", &a) && a.st_size == 3);
    RUN("ls", 0, "hard\ninstalled\nmoved\nsoft\nspace dir\n", "-1", "tree");
    RUN("cp", 0, "", "-a", "tree", "copied");
    CHECK(!stat("copied/hard", &a) && !stat("copied/space dir/original", &b) &&
          a.st_ino == b.st_ino && a.st_nlink == 2);
    RUN("rmdir", 1, NULL, "copied");
    RUN("rm", 0, "", "-r", "copied", "tree");
    CHECK(stat("tree", &a) == -1 && errno == ENOENT);
    RUN("cp", 1, NULL, "missing", "missing-copy");
    RUN("rm", 1, NULL, "missing");
    RUN("sync", 0, "", "words");
    RUN("sync", 0, "", "--file-system", "words");
    RUN("sync", 1, NULL, "--file-system", "missing");
    RUN("sync", 1, NULL, "--data");
    RUN("sync", 1, NULL, "--help-invalid");
    puts("Coreutils file, link, mode, ACL, timestamp and error paths passed");
}

static void text_tools(void) {
    RUN("cat", 0, "b\na\nb", "words");
    RUN("head", 0, "b\n", "-n", "1", "words");
    RUN("tail", 0, "b", "-n", "1", "words");
    RUN("sort", 0, "a\nb\nb\n", "words");
    RUN("sort", 0, "b\nb\na\n", "words", "-r");
    RUN("uniq", 0, "b\na\nb\n", "words");
    RUN("wc", 0, "5 words\n", "-c", "words");
    RUN("cut", 0, "b\na\nb\n", "-c", "1", "words");
    RUN("tac", 0, "ba\nb\n", "words");
    RUN("basename", 0, "leaf\n", "/a/leaf.txt", ".txt");
    RUN("dirname", 0, "/a\n", "/a/leaf");
    RUN("pwd", 0, "/home/coreutils-test\n", "-P");
    RUN("realpath", 0, "/home/coreutils-test/words\n", "words");
    RUN("echo", 0, "native output\n", "native", "output");
    RUN("printf", 0, "value=17\n", "value=%d\\n", "17");
    RUN("seq", 0, "1\n2\n3\n", "3");
    RUN("seq", 0, "0.5\n1.0\n1.5\n", "0.5", "0.5", "1.5");
    RUN("expr", 0, "5\n", "2", "+", "3");
    RUN("expr", 0, "123456789012345678901\n", "123456789012345678900", "+", "1");
    RUN("expr", 0, "3\n", "match", "abcdef", "...");
    RUN("test", 0, "", "-s", "words");
    RUN("test", 1, "", "-e", "missing");
    RUN("[", 0, "", "a", "=", "a", "]");
    RUN("id", 0, "0\n", "-u");
    RUN("whoami", 0, "root\n", "--");
    RUN("uname", 0, "Tunix\n", "-s");
    RUN("uname", 0, "x86_64\n", "-m");
    RUN("date", 0, "2020-01-02\n", "-u", "-d", "2020-01-02", "+%F");
    RUN("env", 0, "native-env\n", "-i", "/usr/bin/echo", "native-env");
    RUN("sleep", 0, "", "0.001");
    const char* const tr[] = {"/usr/bin/tr", "a-z", "A-Z", NULL};
    CHECK(!execute(tr, "words") && !strcmp(output, "B\nA\nB"));
    const char* const base64[] = {"/usr/bin/base64", NULL};
    CHECK(!execute(base64, "words") && !strcmp(output, "YgphCmI=\n"));
    RUN("sha256sum", 0, "5f101d601b6a87bea05697fdac706e14e0da6dbce4d3d8aaa389053dd1da906a  words\n",
        "words");
    puts("Coreutils text, paths, identity, parsing and hash paths passed");
}

static void large_copy(void) {
    enum { blocks = 128, block_bytes = 65536 };
    struct statvfs before, allocated, retired;
    CHECK(!statvfs(".", &before));

    unsigned char *data = malloc(block_bytes), *copy = malloc(block_bytes);
    CHECK(data && copy);
    for (unsigned j = 0; j < block_bytes; ++j)
        data[j] = (j * 17u + j / 251u) % 256u;
    int fd = open("large", O_CREAT | O_WRONLY | O_EXCL, 0600);
    CHECK(fd >= 0);
    for (unsigned i = 0; i < blocks; ++i)
        CHECK(write(fd, data, block_bytes) == block_bytes);
    CHECK(!close(fd));
    CHECK(!statvfs(".", &allocated) && allocated.f_bfree < before.f_bfree &&
          before.f_bfree - allocated.f_bfree >= (blocks * block_bytes) / before.f_frsize);
    RUN("cp", 0, "", "--sparse=always", "large", "large-copy");
    fd = open("large-copy", O_RDONLY);
    CHECK(fd >= 0);
    for (unsigned i = 0; i < blocks; ++i)
        CHECK(read(fd, copy, block_bytes) == block_bytes && !memcmp(data, copy, block_bytes));
    CHECK(!read(fd, copy, 1) && !close(fd));
    RUN("dd", 0, NULL, "if=large", "of=dd-copy", "bs=65536", "count=128", "status=none");
    fd = open("dd-copy", O_RDONLY);
    CHECK(fd >= 0);
    for (unsigned i = 0; i < blocks; ++i)
        CHECK(read(fd, copy, block_bytes) == block_bytes && !memcmp(data, copy, block_bytes));
    CHECK(!close(fd));
    RUN("split", 0, "", "-b", "4194304", "large", "part-");
    struct stat status;
    CHECK(!stat("part-aa", &status) && status.st_size == 4194304 && !stat("part-ab", &status) &&
          status.st_size == 4194304);
    RUN("rm", 0, "", "large", "large-copy", "dd-copy", "part-aa", "part-ab");
    // Last-description retirement may be deferred. Observe actual counter
    // recovery rather than treating unlink's pathname removal as block release.
    for (unsigned attempt = 0; attempt < 1000; ++attempt) {
        CHECK(!statvfs(".", &retired));
        if (retired.f_bfree >= before.f_bfree)
            break;
        usleep(1000);
    }
    CHECK(retired.f_bfree >= before.f_bfree);
    free(data);
    free(copy);
    puts("Coreutils binary 8-MiB copy, dd and split verification passed");
}

int main(int argc, char** argv) {
    CHECK(argc == 2 && (!strcmp(argv[1], "ext2") || !strcmp(argv[1], "ext4")));
    CHECK(!setenv("LC_ALL", "C", 1) && !setenv("TZ", "UTC0", 1));
    CHECK(!setenv("PATH", "/usr/bin:/bin", 1));
    CHECK(!mkdir("/home/coreutils-test", 0700) && !chdir("/home/coreutils-test"));
    save("words", "b\na\nb", 5);
    for (size_t i = 0; i < sizeof(commands) / sizeof(commands[0]); ++i) {
        char path[128];
        snprintf(path, sizeof(path), "/usr/bin/%s", commands[i]);
        const char* const version[] = {path, "--version", NULL};
        if (!strcmp(commands[i], "test") || !strcmp(commands[i], "["))
            continue;
        int status = execute(version, NULL);
        const int expected = !strcmp(commands[i], "false") ? 1 : 0;
        if (status != expected || !strstr(output, "coreutils") || !strstr(output, "9.12")) {
            printf("Coreutils version failure: %s status=%d output=[%s]\n", path, status, output);
            fflush(stdout);
            return 76;
        }
    }
    printf("Coreutils installed profile startup passed: commands=%zu\n",
           sizeof(commands) / sizeof(commands[0]));
    fflush(stdout);
    filesystem_query(argv[1]);
    directories();
    files();
    text_tools();
    RUN("nice", 0, "5\n", "-n", "5", "/usr/bin/nice");
    large_copy();
    RUN("du", 0, NULL, "-s", ".");
    RUN("rm", 0, "", "words");
    CHECK(!chdir("/home") && !rmdir("coreutils-test"));
    printf("Coreutils native command suite passed: checks=%u executions=%u\n", checks, executions);
    return 0;
}
