// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(expr)                                                                                \
    do {                                                                                           \
        if (!(expr)) {                                                                             \
            printf("SDK failure at exec.c:%d errno=%d\n", __LINE__, errno);                        \
            return 1;                                                                              \
        }                                                                                          \
    } while (0)

static int script(const char* path, const char* text, mode_t mode) {
    int fd = open(path, O_CREAT | O_EXCL | O_WRONLY, 0700);
    return fd >= 0 && write(fd, text, strlen(text)) == (ssize_t)strlen(text) && !close(fd) &&
           !chmod(path, mode);
}

/* Real executable contents with a sparse debug tail. The file size stresses
 * admission independently of RAM pressure, just as detached debug data would. */
static int padded(const char* original, const char* destination) {
    int in = open(original, O_RDONLY), out = open(destination, O_CREAT | O_EXCL | O_WRONLY, 0755);
    CHECK(in >= 0 && out >= 0);
    char bytes[8192];
    ssize_t n;
    while ((n = read(in, bytes, sizeof(bytes))) > 0)
        CHECK(write(out, bytes, n) == n);
    CHECK(!n && !ftruncate(out, 48 * 1024 * 1024) && !close(out) && !close(in));
    return 0;
}

int main(int argc, char** argv, char** envp) {
    if (argc == 83 && !strcmp(argv[1], "variadic"))
        return strcmp(argv[82], "last") != 0;
    if (argc > 1) {
        CHECK(argc == 134 && !strcmp(argv[0], "./compiler") && !strcmp(argv[1], "two words") &&
              !strcmp(argv[2], "./inner") && !strcmp(argv[3], "outer-option") &&
              !strcmp(argv[4], "./outer") && !strcmp(argv[5], "start") &&
              !strcmp(argv[133], "end") && !argv[134]);
        CHECK(geteuid() == 1234 && envp[0] && !envp[1] && strlen(envp[0]) == 100003 &&
              !memcmp(envp[0], "CC=", 3) && envp[0][100002] == 'x');
        for (unsigned i = 6; i < 133; ++i)
            CHECK(!*argv[i]);
        return 0;
    }
    char directory[] = "/tmp/sdk-exec-XXXXXX";
    CHECK(mkdtemp(directory) && !chmod(directory, 0755) && !chdir(directory));
    char plugin_name[201];
    memset(plugin_name, 'p', sizeof(plugin_name) - 1);
    plugin_name[sizeof(plugin_name) - 1] = 0;
    CHECK(!padded("/usr/bin/sdk-exec", "compiler") &&
          !padded("/usr/lib/sdk-test/plugin.so", plugin_name));
    char module[PATH_MAX];
    CHECK(snprintf(module, sizeof(module), "%s/%s", directory, plugin_name) > 0);
    void* plugin = dlopen(module, RTLD_NOW);
    CHECK(plugin && dlsym(plugin, "plugin_page"));
    void* again = dlopen(module, RTLD_NOW);
    CHECK(again && dlsym(plugin, "plugin_page") == dlsym(again, "plugin_page") && !dlclose(again));
    CHECK(script("inner", "#! ./compiler\t two words  \n", 0755) &&
          script("outer", "#!./inner outer-option\n", 04755) &&
          script("cycle", "#!./cycle\n", 0755) &&
          script("unknown", "#!/missing-interpreter\n", 0755) &&
          script("denied", "#!./compiler\n", 0644));

    char *args[132] = {"discard", "start"}, *env[] = {NULL, NULL};
    for (unsigned i = 2; i < 129; ++i)
        args[i] = "";
    args[129] = "end";
    env[0] = malloc(ARG_MAX + 1);
    CHECK(env[0] && sysconf(_SC_ARG_MAX) == 2 * 1024 * 1024);
    memset(env[0], 'x', ARG_MAX);
    env[0][ARG_MAX] = 0;
    CHECK(execve("./outer", args, env) == -1 && errno == E2BIG);
    memcpy(env[0], "CC=", 3);
    env[0][100003] = 0;
    CHECK(execve("./cycle", args, env) == -1 && errno == ELOOP);
    CHECK(execve("./denied", args, env) == -1 && errno == EACCES);
    CHECK(execve("./unknown", args, env) == -1 && errno == ENOENT);
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        CHECK(!setuid(1234));
        posix_spawn_file_actions_t actions;
        CHECK(!posix_spawn_file_actions_init(&actions));
        for (unsigned i = 0; i < 80; ++i)
            CHECK(!posix_spawn_file_actions_addclose(&actions, 100 + i));
        pid_t worker;
        CHECK(!posix_spawn(&worker, "./outer", &actions, NULL, args, env));
        int status;
        CHECK(waitpid(worker, &status, 0) == worker && WIFEXITED(status) && !WEXITSTATUS(status));
        CHECK(!posix_spawn_file_actions_destroy(&actions));
        struct rlimit limit = {65536, 65536};
        CHECK(!setrlimit(RLIMIT_STACK, &limit) && execve("./compiler", args, env) == -1 &&
              errno == E2BIG);
        _exit(0);
    }
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
    child = fork();
    CHECK(child >= 0);
    if (!child) {
        /* Exercise the async-signal-safe libc variadic path past its inline vector. */
#define TEN "", "", "", "", "", "", "", "", "", ""
        execl("./compiler", "compiler", "variadic", TEN, TEN, TEN, TEN, TEN, TEN, TEN, TEN, "last",
              (char*)NULL);
#undef TEN
        _exit(2);
    }
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
    CHECK(!dlclose(plugin));
    free(env[0]);
    CHECK(!unlink("compiler") && !unlink(plugin_name) && !unlink("inner") && !unlink("outer") &&
          !unlink("cycle") && !unlink("unknown") && !unlink("denied") && !chdir("/") &&
          !rmdir(directory));
    puts("SDK compiler-sized images, large exec vectors and interpreter chains passed");
    return 0;
}
