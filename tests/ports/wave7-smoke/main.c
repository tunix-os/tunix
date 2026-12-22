// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

/* Exercise native ELF programs and libraries on a disposable ext2 root. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <uuid/uuid.h>
#include <sched.h>

#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            printf("Wave7 failure line=%u errno=%d: %s\n", __LINE__, errno, #x);                   \
            exit(73);                                                                              \
        }                                                                                          \
    } while (0)

static char output[16384];

/* Input is an anonymous seekable stream; output is drained before waiting so
 * larger fdisk diagnostics cannot fill a pipe and deadlock the parent. */
static void execute(const char* const args[], const char* input) {
    FILE* source = tmpfile();
    CHECK(source && (!input || fputs(input, source) >= 0) && !fseek(source, 0, SEEK_SET));
    int pipefd[2];
    CHECK(!pipe(pipefd));
    fflush(stdout);
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        close(pipefd[0]);
        if (dup2(fileno(source), 0) < 0 || dup2(pipefd[1], 1) < 0 || dup2(pipefd[1], 2) < 0)
            _exit(125);
        close(pipefd[1]);
        execv(args[0], (char* const*)args);
        _exit(126);
    }
    CHECK(!fclose(source) && !close(pipefd[1]));
    size_t used = 0;
    char chunk[2048];
    for (;;) {
        ssize_t n = read(pipefd[0], chunk, sizeof(chunk));
        if (n < 0 && errno == EINTR)
            continue;
        CHECK(n >= 0);
        if (!n)
            break;
        size_t keep = (size_t)n < sizeof(output) - used - 1 ? (size_t)n : sizeof(output) - used - 1;
        memcpy(output + used, chunk, keep);
        used += keep;
    }
    output[used] = 0;
    int status;
    CHECK(!close(pipefd[0]) && waitpid(child, &status, 0) == child);
    if (status)
        printf("Wave7 command=%s status=%d output=%s\n", args[0], status, output);
    CHECK(WIFEXITED(status) && !WEXITSTATUS(status));
}

int main(void) {
    cpu_set_t* mask = CPU_ALLOC(1031);
    size_t size = CPU_ALLOC_SIZE(1031);
    CHECK(mask && size >= 129);
    CPU_ZERO_S(size, mask);
    CPU_SET_S(1030, size, mask);
    CPU_SET_S(7, size, mask);
    CHECK(CPU_COUNT_S(size, mask) == 2 && CPU_ISSET_S(1030, size, mask));
    CPU_CLR_S(7, size, mask);
    CHECK(CPU_COUNT_S(size, mask) == 1);
    CPU_FREE(mask);
    char hostname[65], short_name[1];
    CHECK(!gethostname(hostname, sizeof(hostname)) && !strcmp(hostname, "tunix"));
    CHECK(gethostname(short_name, sizeof(short_name)) == -1 && errno == ENAMETOOLONG);

    uuid_t a, b;
    char text[37];
    uuid_generate_random(a);
    uuid_unparse_lower(a, text);
    CHECK(!uuid_parse(text, b) && !uuid_compare(a, b) && (a[6] >> 4) == 4);
    const char* uuid[] = {"/usr/bin/uuidgen", "--random", NULL};
    execute(uuid, NULL);
    CHECK(strlen(output) == 37 && output[36] == '\n');
    output[36] = 0;
    CHECK(!uuid_parse(output, b) && uuid_compare(a, b));

    const char* editor[] = {"/usr/bin/ed", "-s", NULL};
    execute(editor, "a\nalpha\nbeta\n.\n1s/alpha/edited/\nw /home/ed-result\nq\n");
    int file = open("/home/ed-result", O_RDONLY | O_CLOEXEC);
    char edited[32] = {0};
    CHECK(file >= 0 && read(file, edited, sizeof(edited)) == 12 &&
          !strcmp(edited, "edited\nbeta\n"));
    CHECK(!fsync(file) && !close(file));

    file = open("/home/wave7-disk.img", O_CREAT | O_TRUNC | O_RDWR | O_CLOEXEC, 0600);
    CHECK(file >= 0 && !ftruncate(file, 32 * 1024 * 1024) && !close(file));
    const char* partition[] = {"/usr/sbin/sfdisk", "/home/wave7-disk.img", NULL};
    execute(partition, "label: gpt\nsize=8M,type=L\n");
    const char* dump[] = {"/usr/sbin/sfdisk", "--dump", "/home/wave7-disk.img", NULL};
    execute(dump, NULL);
    CHECK(strstr(output, "label: gpt") && strstr(output, "16384"));
    const char* list[] = {"/usr/sbin/fdisk", "--list", "/home/wave7-disk.img", NULL};
    execute(list, NULL);
    CHECK(strstr(output, "Linux filesystem") && strstr(output, "33554432"));
    const char* probe[] = {"/usr/sbin/blkid",      "--probe", "--output", "export",
                           "/home/wave7-disk.img", NULL};
    execute(probe, NULL);
    CHECK(strstr(output, "PTTYPE=gpt"));
    file = open("/home/wave7-disk.img", O_RDONLY | O_CLOEXEC);
    CHECK(file >= 0 && !fsync(file) && !close(file));
    puts("Wave7 portable programs and libraries passed");
    return 0;
}
