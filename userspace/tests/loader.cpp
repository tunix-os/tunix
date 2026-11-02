#include <tunix.h>
#include <dlfcn.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>

namespace {
unsigned events[4];
bool recursive;
int exit_report = -1;
unsigned slow_constructor, constructor_entered, constructor_release;

void check(bool okay, const char* why) {
    if (okay)
        return;
    const auto* detail = dlerror();
    printf("loader: FAILED %s (%s)\n", why, detail ? detail : "no loader error");
    _exit(109);
}

void fault(int) {
    _exit(43);
}

struct Worker {
    unsigned start = 0, ready = 0, finish = 0;
    int (*touch)() = nullptr;
    int (*registration)() = nullptr;
};

void* work(void* pointer) {
    auto& state = *static_cast<Worker*>(pointer);
    while (!__atomic_load_n(&state.start, __ATOMIC_ACQUIRE))
        sched_yield();
    check(state.touch() == 12 && !state.registration(), "existing thread dynamic TLS");
    __atomic_store_n(&state.ready, 1u, __ATOMIC_RELEASE);
    while (!__atomic_load_n(&state.finish, __ATOMIC_ACQUIRE))
        sched_yield();
    return nullptr;
}
}

extern "C" void loader_event(int event) {
    __atomic_add_fetch(&events[event], 1u, __ATOMIC_RELAXED);
    if (event == 1 && __atomic_load_n(&slow_constructor, __ATOMIC_ACQUIRE)) {
        __atomic_store_n(&constructor_entered, 1u, __ATOMIC_RELEASE);
        while (!__atomic_load_n(&constructor_release, __ATOMIC_ACQUIRE))
            sched_yield();
    }
    if (event == 2) {
        if (exit_report >= 0)
            check(write(exit_report, "f", 1) == 1, "exit finalizer report");
        auto* main = dlopen(nullptr, RTLD_NOW);
        check(main && !dlclose(main), "reentrant finalizer");
    }
    if (event == 1 && recursive) {
        void* handle = dlopen("libloader.so", RTLD_NOW);
        check(handle && dlsym(handle, "loader_touch") && !dlclose(handle), "recursive constructor");
    }
}

extern "C" void compatibility_tests();

extern "C" void loader_tests() {
    check(!dlopen("missing-library.so", RTLD_NOW) && dlerror() && !dlerror(),
          "missing/error consumption");
    check(!dlopen("libloader.so", RTLD_LAZY) && dlerror(), "unsupported lazy binding");
    // The native interpreter is a valid mapped ELF but lacks the SysV symbol
    // graph required of a runtime DSO. Repeated late rejection must roll back
    // all staging slots; the following valid load still has full capacity.
    for (unsigned retry = 0; retry < 70; ++retry)
        check(!dlopen("ld-tunix.so", RTLD_NOW) && dlerror(), "late staging rollback");
    const auto confined = fork();
    check(confined >= 0, "confined loader fork");
    if (!confined) {
        check(!tunix_syscall6(TU_CAP_ENTER, 0, 0, 0, 0, 0, 0), "loader confinement entry");
        check(!dlopen("libloader.so", RTLD_NOW) && dlerror(), "confined pathname denial");
        _exit(0);
    }
    int confined_status;
    check(waitpid(confined, &confined_status, 0) == confined && WIFEXITED(confined_status) &&
              !WEXITSTATUS(confined_status),
          "confined loader result");
    Worker state;
    pthread_t worker;
    check(!pthread_create(&worker, nullptr, work, &state), "preexisting worker");
    recursive = true;
    void* handle = dlopen("libloader.so", RTLD_NOW);
    check(handle && events[1] == 1, "load/constructor");
    auto scope_value = reinterpret_cast<int (*)()>(dlsym(handle, "loader_scope_value"));
    check(scope_value && scope_value() == 42, "handle root precedes an earlier dependency");
    scope_value = reinterpret_cast<int (*)()>(dlsym(RTLD_DEFAULT, "loader_scope_value"));
    check(scope_value && scope_value() == 31, "default scope retains startup precedence");
    state.touch = reinterpret_cast<int (*)()>(dlsym(handle, "loader_touch"));
    state.registration = reinterpret_cast<int (*)()>(dlsym(handle, "loader_register"));
    check(state.touch && state.registration && state.touch() == 12, "main dynamic TLS");
    auto* variable = static_cast<int*>(dlsym(handle, "loader_tls"));
    check(variable && *variable == 12, "TLS dlsym");
    check(!dlsym(RTLD_DEFAULT, "loader_touch") && dlerror(), "local scope");
    pthread_t peers[4];
    for (auto& peer : peers)
        check(!pthread_create(
                  &peer, nullptr,
                  [](void*) -> void* {
                      for (int n = 0; n < 16; ++n) {
                          auto* shared = dlopen("libloader.so", RTLD_NOW);
                          check(shared, "concurrent open");
                          auto fn = reinterpret_cast<int (*)()>(dlsym(shared, "loader_touch"));
                          check(fn && fn() == 12 + n, "future thread TLS");
                          check(!dlclose(shared), "concurrent close");
                      }
                      return nullptr;
                  },
                  nullptr),
              "concurrent loader thread");
    for (auto peer : peers)
        check(!pthread_join(peer, nullptr), "concurrent join");
    check(events[1] == 1 && !events[2], "shared load initializes exactly once");
    __atomic_store_n(&state.start, 1u, __ATOMIC_RELEASE);
    while (!__atomic_load_n(&state.ready, __ATOMIC_ACQUIRE))
        sched_yield();
    const auto child = fork();
    check(child >= 0, "fork loader state");
    if (!child) {
        check(state.touch() == 13 && !dlclose(handle), "fork independent close");
        _exit(0);
    }
    int status;
    check(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status),
          "fork result");
    check(!dlclose(handle) && !events[2], "TLS destructor retains module");
    check(!dlsym(handle, "loader_touch") && dlerror() && dlclose(handle) == -1 && dlerror(),
          "stale handle");
    __atomic_store_n(&state.finish, 1u, __ATOMIC_RELEASE);
    check(!pthread_join(worker, nullptr), "join destructor worker");
    check(events[2] == 1 && events[3] == 1, "deferred finalizer and TLS destructor");
    auto probe = fork();
    check(probe >= 0, "unmapped code probe");
    if (!probe) {
        signal(SIGSEGV, fault);
        state.touch();
        _exit(99);
    }
    check(waitpid(probe, &status, 0) == probe &&
              ((WIFEXITED(status) && WEXITSTATUS(status) == 43) ||
               (WIFSIGNALED(status) && WTERMSIG(status) == SIGSEGV)),
          "final close reclaims executable mapping");
    handle = dlopen("/lib/libloader.so", RTLD_NOW | RTLD_GLOBAL);
    check(handle && events[1] == 2, "reload new incarnation");
    auto touch = reinterpret_cast<int (*)()>(dlsym(RTLD_DEFAULT, "loader_touch"));
    check(touch && touch() == 12, "global scope and fresh TLS");
    check(!dlclose(handle) && events[2] == 2, "second reclamation");
    __atomic_store_n(&slow_constructor, 1u, __ATOMIC_RELEASE);
    pthread_t loading;
    check(!pthread_create(
              &loading, nullptr, [](void*) -> void* { return dlopen("libloader.so", RTLD_NOW); },
              nullptr),
          "slow constructor thread");
    while (!__atomic_load_n(&constructor_entered, __ATOMIC_ACQUIRE))
        sched_yield();
    check(fork() == -1 && errno == EAGAIN, "fork refuses a foreign unfinished callback");
    __atomic_store_n(&constructor_release, 1u, __ATOMIC_RELEASE);
    void* loaded;
    check(!pthread_join(loading, &loaded) && loaded, "constructor completes outside registry lock");
    check(!dlclose(loaded) && events[2] == 3, "slow constructor module retires");
    int report[2];
    check(!pipe(report), "exit finalizer pipe");
    auto exiting = fork();
    check(exiting >= 0, "exit finalizer fork");
    if (!exiting) {
        close(report[0]);
        exit_report = report[1];
        check(dlopen("libloader.so", RTLD_NOW), "leave handle for process exit");
        exit(0);
    }
    close(report[1]);
    check(waitpid(exiting, &status, 0) == exiting && WIFEXITED(status) && !WEXITSTATUS(status),
          "exit finalizer status");
    char finished[2];
    check(read(report[0], finished, sizeof(finished)) == 1 && finished[0] == 'f',
          "process exit runs finalizer once");
    close(report[0]);
    compatibility_tests();
    puts("userspace: runtime loader scopes/TLS/fork/destructors/reclamation passed");
}
