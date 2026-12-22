// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <tunix.h>
#include <tunix/service_adapter.h>
#include <tunix/service_io.h>
#include <dlfcn.h>
#include <link.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>

namespace {
unsigned events[4];
bool recursive;
int exit_report = -1;
unsigned slow_constructor, constructor_entered, constructor_release;
constexpr unsigned thread_destructors = 192;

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
    check(state.touch() == 12, "existing thread dynamic TLS");
    for (unsigned i = 0; i < thread_destructors; ++i)
        check(!state.registration(), "demand-allocated TLS destructor");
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
extern "C" void loadable_adapter_tests(int);

extern "C" int shared_ifunc();
extern "C" int loader_version();

extern "C" void loader_tests() {
    using Query = int (*)();
    check(loader_version() == 23, "startup version requirement");
    auto old = reinterpret_cast<Query>(dlvsym(RTLD_DEFAULT, "loader_version", "TUNIX_TEST_1"));
    auto next = reinterpret_cast<Query>(dlsym(RTLD_NEXT, "loader_version"));
    check(old && old() == 17 && next && next() == 23 &&
              !dlvsym(RTLD_DEFAULT, "loader_version", "missing") && dlerror(),
          "symbol versions and NEXT");
    check(!dlopen("libloader.so", RTLD_NOLOAD | RTLD_NOW) && dlerror(), "no load on miss");
    check(shared_ifunc() == 83, "startup IFUNC call");
    auto* indirect_handle = dlopen("libloader.so", RTLD_NOW | RTLD_GLOBAL);
    check(indirect_handle, "IFUNC library load");
    auto indirect = reinterpret_cast<int (*)()>(dlsym(indirect_handle, "loader_ifunc"));
    auto slot = reinterpret_cast<int (**)()>(dlsym(indirect_handle, "loader_ifunc_pointer"));
    check(indirect && indirect() == 83 && slot && *slot == indirect && (*slot)() == 83,
          "IFUNC dlsym and data relocation");
    check(!dlsym(indirect_handle, "loader_bad_ifunc") && dlerror(), "IFUNC invalid target refusal");
    check(dlsym(indirect_handle, "loader_ifunc") == reinterpret_cast<void*>(indirect),
          "IFUNC lookup after refusal");
    auto local = reinterpret_cast<int (*)()>(dlsym(RTLD_DEFAULT, "loader_local_ifunc"));
    check(local && local() == 91, "IFUNC default-scope lookup");
    auto present = dlopen("libloader.so", RTLD_LAZY | RTLD_NOLOAD);
    check(present && !dlclose(present), "NOLOAD holds existing module");
    auto imported = reinterpret_cast<Query>(dlsym(indirect_handle, "loader_imported_version"));
    Dl_info address{};
    link_map* mapping = nullptr;
    const Elf64_Phdr* headers = nullptr;
    check(imported && imported() == 23 && dladdr(reinterpret_cast<void*>(imported), &address) &&
              address.dli_sname && !strcmp(address.dli_sname, "loader_imported_version") &&
              !dlinfo(indirect_handle, RTLD_DI_LINKMAP, &mapping) && mapping &&
              mapping->l_addr == uintptr_t(address.dli_fbase) &&
              dlinfo(indirect_handle, RTLD_DI_PHDR, &headers) > 0 && headers,
          "address, link map and program headers");
    check(dl_iterate_phdr(
              [](dl_phdr_info* image, size_t size, void* value) {
                  check(size >= sizeof(*image), "iteration record");
                  if (strcmp(image->dlpi_name, "/lib/libloader.so"))
                      return 0;
                  check(!dlclose(value) && !events[2] && image->dlpi_tls_modid &&
                            image->dlpi_phnum && image->dlpi_phdr,
                        "callback pins its cohort");
                  // Gnulib and other consumers walk the public dynamic table while
                  // the iteration pin is the only thing keeping this image mapped.
                  const ElfW(Rela)* jumps = nullptr;
                  size_t bytes = 0;
                  for (unsigned i = 0; i < image->dlpi_phnum; ++i) {
                      const auto& segment = image->dlpi_phdr[i];
                      if (segment.p_type != PT_DYNAMIC)
                          continue;
                      auto* tags =
                          reinterpret_cast<const ElfW(Dyn)*>(image->dlpi_addr + segment.p_vaddr);
                      for (size_t j = 0;
                           j < segment.p_memsz / sizeof(*tags) && tags[j].d_tag != DT_NULL; ++j) {
                          if (tags[j].d_tag == DT_JMPREL)
                              jumps = reinterpret_cast<const ElfW(Rela)*>(image->dlpi_addr +
                                                                          tags[j].d_un.d_ptr);
                          if (tags[j].d_tag == DT_PLTRELSZ)
                              bytes = tags[j].d_un.d_val;
                      }
                  }
                  check(jumps && bytes && bytes % sizeof(*jumps) == 0,
                        "public dynamic relocation table");
                  bool imported_function = false;
                  for (size_t i = 0; i < bytes / sizeof(*jumps); ++i) {
                      const auto r = jumps[i].r_info;
                      if (ELF64_R_TYPE(r) == R_X86_64_JUMP_SLOT && ELF64_R_SYM(r) != SHN_UNDEF)
                          imported_function = true;
                  }
                  check(imported_function, "public ELF relocation fields");
                  return 45;
              },
              indirect_handle) == 45 &&
              events[2] == 1,
          "iteration releases the last module pin");
    memset(events, 0, sizeof(events));
    check(!dlopen("missing-library.so", RTLD_NOW) && dlerror() && !dlerror(),
          "missing/error consumption");
    check(!dlopen("libloader.so", RTLD_LAZY | RTLD_NOW) && dlerror(), "conflicting flags");
    // The native interpreter is itself an executable PIE. Repeated late
    // rejections must release staging storage and leave handles usable.
    for (unsigned retry = 0; retry < 70; ++retry)
        check(!dlopen("ld-tunix.so", RTLD_NOW) && dlerror(), "late staging rollback");
    const auto retained = fork();
    check(retained >= 0, "nodelete fork");
    if (!retained) {
        auto* module = dlopen("libloader.so", RTLD_LAZY | RTLD_NODELETE);
        check(module && !dlclose(module) && !events[2], "retained module");
        module = dlopen("libloader.so", RTLD_NOW | RTLD_NOLOAD);
        check(module && !dlclose(module) && events[1] == 1, "no reinitialization");
        _exit(0);
    }
    int retained_status;
    check(waitpid(retained, &retained_status, 0) == retained && WIFEXITED(retained_status) &&
              !WEXITSTATUS(retained_status),
          "nodelete child");
    puts("userspace: GNU hash/RELR/versions and pinned loader enumeration passed");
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
    check(events[2] == 1 && events[3] == thread_destructors,
          "deferred finalizer and all TLS destructors");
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
    void* opened[384];
    for (auto& reference : opened) {
        reference = dlopen("libloader.so", RTLD_NOW);
        check(reference && dlsym(reference, "loader_touch"), "dynamic loader handle index growth");
    }
    for (unsigned i = 0; i < sizeof(opened) / sizeof(*opened); ++i) {
        auto* reference = opened[(i * 53) % (sizeof(opened) / sizeof(*opened))];
        check(!dlclose(reference) && !dlsym(reference, "loader_touch") && dlerror(),
              "dynamic loader handle index retirement");
    }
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
    loadable_adapter_tests(-1);
    puts("userspace: runtime loader scopes/TLS/fork/destructors/reclamation passed");
}

namespace {
int adapter_signal_fd;
volatile sig_atomic_t adapter_signal_result;

void adapter_signal(int) {
    adapter_signal_result = write(adapter_signal_fd, "s", 1) == 1;
}

struct AdapterPeer {
    int fd;
    unsigned (*calls)();
    uint64_t identity;
};

int adapter_peer(void* value) {
    auto& peer = *static_cast<AdapterPeer*>(value);
    const auto before = peer.calls();
    return write(peer.fd, "v", 1) == 1 && peer.calls() == before &&
                   tunix_service_adapter_unregister(peer.identity) == EINVAL
               ? 0
               : 1;
}
}

extern "C" void loadable_adapter_tests(int stream) {
    void* module = dlopen("libloader.so", RTLD_NOW);
    check(module, "adapter module load");
    auto descriptor =
        reinterpret_cast<const tunix_service_adapter* (*)(int)>(dlsym(module, "loader_adapter"));
    auto calls = reinterpret_cast<unsigned (*)()>(dlsym(module, "loader_adapter_calls"));
    auto busy = reinterpret_cast<void (*)(unsigned)>(dlsym(module, "loader_adapter_busy"));
    auto hold = reinterpret_cast<void (*)(unsigned)>(dlsym(module, "loader_adapter_hold"));
    auto entered = reinterpret_cast<unsigned (*)()>(dlsym(module, "loader_adapter_entered"));
    auto malformed =
        reinterpret_cast<void (*)(unsigned)>(dlsym(module, "loader_adapter_malformed"));
    auto signal_once = reinterpret_cast<void (*)()>(dlsym(module, "loader_adapter_signal"));
    check(descriptor && calls && busy && hold && entered && malformed && signal_once,
          "adapter exports");
    const int fd = stream >= 0 ? stream : open("/dev/null", O_RDWR);
    check(fd >= 0, "adapter descriptor");
    const auto* callbacks = descriptor(fd);
    const auto old_read = callbacks->read;
    if (stream < 0) {
        uint64_t bulk[96]{};
        for (auto& token : bulk)
            check(!tunix_service_adapter_register(module, callbacks, &token) && token,
                  "grow adapter registrations across banks");
        for (unsigned i = 0; i < 95; ++i)
            check(!tunix_service_adapter_unregister(bulk[i]), "retire adapter by exact identity");
        const auto before = calls();
        check(write(fd, "g", 1) == 1 && calls() == before + 1, "dispatch reaches a later bank");
        check(!tunix_service_adapter_unregister(bulk[95]), "retire last adapter");
    }
    uint64_t id = 0;
    auto invalid = *callbacks;
    invalid.retire = reinterpret_cast<int (*)()>(uintptr_t(1));
    check(tunix_service_adapter_register(module, &invalid, &id) == EINVAL,
          "reject callback outside pinned code");
    errno = EAGAIN;
    check(!tunix_service_adapter_register(module, callbacks, &id) && errno == EAGAIN && id,
          "adapter registration preserves errno");
    const auto finalized = events[2];
    check(!dlclose(module) && events[2] == finalized, "registration pins callback closure");
    char byte;
    const auto before_first = calls();
    check(write(fd, "a", 1) == 1 && calls() == before_first + 1, "loaded callback reached");
    if (stream >= 0) {
        check(read(fd, reinterpret_cast<void*>(1), 1) == -1 && errno == EFAULT,
              "loaded checked copy cancellation");
        check(read(fd, &byte, 1) == 1 && byte == 'a', "loaded stream ACK preserves bytes");
    }
    adapter_signal_fd = fd;
    adapter_signal_result = 0;
    sigset_t signal_set, saved_mask;
    sigemptyset(&signal_set);
    sigaddset(&signal_set, SIGUSR1);
    check(!pthread_sigmask(SIG_UNBLOCK, &signal_set, &saved_mask), "adapter signal unmask");
    auto prior_handler = signal(SIGUSR1, adapter_signal);
    const auto before_signal = calls();
    signal_once();
    check(write(fd, "p", 1) == 1 && adapter_signal_result && calls() == before_signal + 1,
          "signal reentry bypasses loaded callbacks");
    signal(SIGUSR1, prior_handler);
    pthread_sigmask(SIG_SETMASK, &saved_mask, nullptr);
    if (stream >= 0) {
        char pair[2];
        check(read(fd, pair, 2) == 2 && pair[0] == 's' && pair[1] == 'p',
              "signal and outer request execute once each");
    }
    auto* stack = static_cast<char*>(
        mmap(nullptr, 65536, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    check(stack != MAP_FAILED, "adapter shared VM stack");
    AdapterPeer peer{fd, calls, id};
    auto vm =
        clone(adapter_peer, stack + 65536, TU_CLONE_VM | SIGCHLD, &peer, nullptr, nullptr, nullptr);
    int vm_status;
    check(vm > 0 && waitpid(vm, &vm_status, 0) == vm && WIFEXITED(vm_status) &&
              !WEXITSTATUS(vm_status),
          "shared VM process cannot invoke or unregister parent callbacks");
    check(!munmap(stack, 65536), "adapter shared VM stack retired");
    if (stream >= 0)
        check(read(fd, &byte, 1) == 1 && byte == 'v', "shared VM mediated request");
    malformed(1);
    check(write(fd, "x", 1) == -1 && errno == EIO, "malformed completion never falls back");
    malformed(0);
    const auto raw = tunix_syscall6(TU_FORK, 0, 0, 0, 0, 0, 0);
    check(raw >= 0, "raw adapter fork");
    if (!raw) {
        const auto before = calls();
        check(write(fd, "r", 1) == 1 && calls() == before, "raw fork disables callbacks");
        if (stream >= 0)
            check(read(fd, &byte, 1) == 1 && byte == 'r', "raw fork mediated stream");
        _exit(0);
    }
    int raw_status;
    check(waitpid(raw, &raw_status, 0) == raw && WIFEXITED(raw_status) && !WEXITSTATUS(raw_status),
          "raw adapter fork status");
    const auto child = fork();
    check(child >= 0, "adapter fork");
    if (!child) {
        const auto before = calls();
        check(tunix_service_adapter_unregister(id) == ENOENT,
              "child cannot retire inherited adapter pin");
        check(write(fd, "b", 1) == 1 && calls() == before, "inherited registration disabled");
        if (stream >= 0)
            check(read(fd, &byte, 1) == 1 && byte == 'b', "child mediated stream");
        auto* fresh = dlopen("libloader.so", RTLD_NOW);
        uint64_t next;
        check(fresh && !tunix_service_adapter_register(fresh, descriptor(fd), &next) && next != id,
              "child fresh registration");
        check(write(fd, "c", 1) == 1 && calls() == before + 1, "child fresh callback");
        if (stream >= 0)
            check(read(fd, &byte, 1) == 1 && byte == 'c', "child fresh stream");
        check(!tunix_service_adapter_unregister(next) && !dlclose(fresh) && events[2] == finalized,
              "inherited pin retained after fresh registration retires");
        _exit(0);
    }
    int status;
    check(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status),
          "adapter child completion");
    hold(1);
    pthread_t active_worker;
    check(!pthread_create(
              &active_worker, nullptr,
              [](void* argument) -> void* {
                  const auto descriptor = int(uintptr_t(argument));
                  return reinterpret_cast<void*>(uintptr_t(write(descriptor, "f", 1)));
              },
              reinterpret_cast<void*>(uintptr_t(fd))),
          "active adapter worker");
    while (!entered())
        sched_yield();
    check(tunix_service_adapter_unregister(id) == EBUSY && events[2] == finalized,
          "active call retains callback pin");
    const auto in_flight_child = fork();
    check(in_flight_child >= 0, "fork with active adapter frame");
    if (!in_flight_child) {
        check(tunix_service_adapter_unregister(id) == ENOENT && events[2] == finalized,
              "inherited vanished-thread count retains pin");
        _exit(0);
    }
    check(waitpid(in_flight_child, &status, 0) == in_flight_child && WIFEXITED(status) &&
              !WEXITSTATUS(status),
          "in-flight fork child completion");
    hold(0);
    void* worker_result;
    check(!pthread_join(active_worker, &worker_result) && uintptr_t(worker_result) == 1,
          "admitted callback finishes after admission closes");
    if (stream >= 0)
        check(read(fd, &byte, 1) == 1 && byte == 'f', "drain completed callback output");
    busy(1);
    check(tunix_service_adapter_unregister(id) == EBUSY && events[2] == finalized,
          "busy cleanup retains code");
    const auto before = calls();
    check(write(fd, "d", 1) == 1 && calls() == before, "closed admission stays closed");
    if (stream >= 0)
        check(read(fd, &byte, 1) == 1 && byte == 'd', "fallback with retained mapping");
    busy(0);
    check(!tunix_service_adapter_unregister(id) && events[2] == finalized + 1,
          "drained cleanup releases code");
    check(tunix_service_adapter_unregister(id) == ENOENT, "stale adapter identity");
    check(write(fd, "e", 1) == 1, "descriptor survives adapter retirement");
    if (stream >= 0)
        check(read(fd, &byte, 1) == 1 && byte == 'e', "descriptor fresh binding after retirement");
    else
        close(fd);
    const auto probe = fork();
    check(probe >= 0, "adapter unmap probe fork");
    if (!probe) {
        signal(SIGSEGV, fault);
        old_read(fd, &byte, 1);
        _exit(99);
    }
    check(waitpid(probe, &status, 0) == probe &&
              ((WIFEXITED(status) && WEXITSTATUS(status) == 43) ||
               (WIFSIGNALED(status) && WTERMSIG(status) == SIGSEGV)),
          "adapter code actually unmapped after retirement");
    puts("userspace: loadable adapter pin/fork/drain/reclamation passed");
}
