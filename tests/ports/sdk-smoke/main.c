#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

extern void *library_allocate(void);
extern int *library_errno(void);
static int (*value)(void);

#define CHECK(x) do { if (!(x)) { printf("SDK failure at %d\n", __LINE__); return 70; } } while (0)

static void *thread(void *argument) {
    (void)argument;
    return (void *)(long)(value() == 17 && value() == 18);
}

int main(void) {
    CHECK(library_errno() == &errno);
    void *memory = library_allocate();
    CHECK(memory);
    free(memory);
    void *(*copy)(void *, const void *, size_t) =
        (void *(*)(void *, const void *, size_t))dlsym(RTLD_DEFAULT, "memcpy");
    char bytes[96];
    CHECK(copy && copy(bytes, "native IFUNC", 13) == bytes && !strcmp(bytes, "native IFUNC"));
    void *handle = dlopen("/usr/lib/sdk-test/plugin.so", RTLD_NOW);
    if (!handle) printf("SDK loader: %s\n", dlerror());
    CHECK(handle);
    value = (int (*)(void))dlsym(handle, "plugin_value");
    int *(*plugin_errno)(void) = (int *(*)(void))dlsym(handle, "plugin_errno");
    CHECK(value && plugin_errno && plugin_errno() == &errno);
    CHECK(value() == 17);
    pthread_t worker;
    void *result;
    CHECK(!pthread_create(&worker, NULL, thread, NULL));
    CHECK(!pthread_join(worker, &result) && result == (void *)1);
    CHECK(value() == 18);
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        char *args[] = {"/usr/bin/sdk-static", NULL};
        execv(args[0], args);
        _exit(73);
    }
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
    CHECK(!dlclose(handle));
    if (!access("/usr/bin/bash", X_OK)) {
        child = fork();
        CHECK(child >= 0);
        if (!child) {
            char *args[] = {"/usr/bin/bash", "-c", "v=ok; test \"$v\" = ok", NULL};
            execv(args[0], args);
            _exit(74);
        }
        CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
        puts("SDK packaged Bash passed");
    }
    puts("SDK shared libc TLS fork IFUNC module passed");
    return 0;
}
