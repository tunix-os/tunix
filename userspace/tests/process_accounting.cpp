#include <tunix.h>
#include <tunix/process_info.h>
#include <tunix/terminal_service.h>
#include <pthread.h>
#include <tunix/ipc.h>
#include <stdio.h>
#include <string.h>

namespace {
void print(const char* text) {
    write(1, text, strlen(text));
}

void check(bool ok, const char* what) {
    if (!ok) {
        print("userspace: FAILED accounting ");
        print(what);
        print("\n");
        _exit(255);
    }
}

// Publication is deliberately bounded. A busy remote CPU may invalidate an
// individual observation, so a test must retry rather than interpret it as zero.
tunix_process_info_v2 sample(pid_t pid = 0) {
    for (unsigned retry = 0; retry < 100; ++retry) {
        struct tunix_process_query_v2 query{};
        query.version = 2;
        query.bytes = sizeof(query);
        query.pid = pid ? pid : getpid();
        check(!tunix_process_query_v2(&query) && query.count == 1, "v2 query");
        auto& record = query.records[0];
        if (record.base.valid & TU_PROCESS_CPU_VALID)
            return record;
    }
    check(false, "publication progress");
    return {};
}

void busy() {
    for (unsigned i = 0; i < 30000000; ++i)
        asm volatile("" ::: "memory");
}

void* worker(void* result) {
    busy();
    *static_cast<tunix_process_info_v2*>(result) = sample();
    return nullptr;
}

void sleep_interval() {
    const timespec delay{0, 100000000};
    check(!nanosleep(&delay, nullptr), "sleep");
}

void collect(pid_t pid) {
    int status;
    check(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && !WEXITSTATUS(status),
          "child status");
}
}

extern "C" void process_accounting_tests() {
    tunix_terminal_message forbidden_cells{};
    check(tunix_terminal_service(TU_TERMINAL_CELLS, &forbidden_cells) == -1 && errno == EPERM,
          "ordinary process cannot render cells");
    auto before = sample();
    busy();
    auto active = sample();
    check(active.user_ns > before.user_ns && active.kernel_ns >= before.kernel_ns,
          "userspace attribution");
    for (unsigned i = 0; i < 5000; ++i)
        (void)getpid();
    auto kernel = sample();
    check(kernel.kernel_ns > active.kernel_ns, "syscall attribution");
    sleep_interval();
    auto sleeping = sample();
    const auto wall = sleeping.base.sampled_ns - kernel.base.sampled_ns;
    const auto cpu = sleeping.user_ns - kernel.user_ns + sleeping.kernel_ns - kernel.kernel_ns;
    check(cpu < wall / 2, "sleep excluded from CPU time");

    tunix_process_info_v2 worker_times[2];
    pthread_t threads[2];
    for (unsigned i = 0; i < 2; ++i)
        check(!pthread_create(&threads[i], nullptr, worker, &worker_times[i]), "create worker");
    for (auto thread : threads)
        check(!pthread_join(thread, nullptr), "join worker");
    auto joined = sample();
    for (const auto& observed : worker_times)
        check(joined.user_ns >= observed.user_ns && joined.kernel_ns >= observed.kernel_ns,
              "exited thread totals retained");

    struct tunix_system_info_v2 system{};
    bool valid = false;
    for (unsigned retry = 0; retry < 100 && !valid; ++retry) {
        system.base.version = 2;
        system.base.bytes = sizeof(system);
        check(!tunix_system_query_v2(&system), "system v2");
        valid = true;
        for (unsigned i = 0; i < system.base.online_cpus; ++i)
            valid &= (system.base.cpus[i].valid & TU_CPU_MODES_VALID) != 0;
    }
    uint64_t user = 0, irq = 0, idle = 0;
    for (unsigned i = 0; i < system.base.online_cpus; ++i) {
        user += system.times[i].user_ns;
        irq += system.times[i].irq_ns;
        idle += system.times[i].idle_ns;
    }
    check(valid && user && irq && idle, "system attribution");
    system.base.bytes = sizeof(system.base);
    check(tunix_system_query_v2(&system) == -1 && errno == EINVAL, "v2 size rejection");
    check(tunix_syscall6(TU_PROCESS_QUERY, 1, 0, 0, 0, 0, 0) == -EFAULT, "bad pointer");

    // Isolate VM measurements from pthread stack-cache activity. Repeated
    // samples prefault the observer's own output/stack before measuring mappings.
    const auto child = fork();
    check(child >= 0, "memory fork");
    if (!child) {
        for (unsigned i = 0; i < 3; ++i)
            (void)sample();
        constexpr size_t bytes = 64 * 4096;
        auto* memory = static_cast<volatile char*>(
            mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0));
        check(memory != MAP_FAILED, "lazy reservation");
        const auto lazy = sample();
        for (size_t i = 0; i < bytes; i += 4096)
            memory[i] = 1;
        const auto resident = sample();
        check((resident.base.valid & TU_PROCESS_RSS_VALID) &&
                  resident.resident_bytes >= lazy.resident_bytes + bytes,
              "faulted RAM counted");
        check(!mprotect(const_cast<char*>(memory), bytes, PROT_NONE), "protect none");
        const auto protected_memory = sample();
        check(protected_memory.resident_bytes == resident.resident_bytes,
              "PROT_NONE retains resident RAM");
        check(!mprotect(const_cast<char*>(memory), bytes, PROT_READ | PROT_WRITE),
              "restore access");
        const auto cow = fork();
        check(cow >= 0, "COW fork");
        if (!cow) {
            auto inherited = sample();
            for (size_t i = 0; i < bytes; i += 4096)
                memory[i] = 2;
            auto copied = sample();
            check(copied.resident_bytes == inherited.resident_bytes, "COW preserves RSS");
            _exit(0);
        }
        collect(cow);
        check(memory[0] == 1, "COW isolation");
        const auto mapped = sample();
        check(!munmap(const_cast<char*>(memory), bytes), "unmap");
        auto unmapped = sample();
        check(unmapped.resident_bytes + bytes == mapped.resident_bytes &&
                  unmapped.base.virtual_bytes + bytes == mapped.base.virtual_bytes,
              "unmap releases resident and virtual bytes");
        const int object = tunix_shm_create(8192, O_CLOEXEC);
        check(object >= 0, "shared backing");
        auto* first = static_cast<volatile char*>(
            mmap(nullptr, 8192, PROT_READ | PROT_WRITE, MAP_SHARED, object, 0));
        auto* second = static_cast<volatile char*>(
            mmap(nullptr, 8192, PROT_READ | PROT_WRITE, MAP_SHARED, object, 0));
        check(first != MAP_FAILED && second != MAP_FAILED, "shared aliases");
        const auto reserved = sample();
        first[0] = 3;
        first[4096] = 4;
        check(second[0] == 3 && second[4096] == 4, "shared contents");
        const auto aliased = sample();
        check(aliased.resident_bytes == reserved.resident_bytes + 4 * 4096,
              "RSS counts each shared resident mapping");
        check(!munmap(const_cast<char*>(first), 8192) && !munmap(const_cast<char*>(second), 8192),
              "shared unmap");
        close(object);
        const auto released = sample();
        check(released.resident_bytes + 4 * 4096 == aliased.resident_bytes, "shared RSS release");

        check(!tunix_syscall6(TU_CAP_ENTER, 0, 0, 0, 0, 0, 0), "capability entry");
        check(sample().base.pid == getpid(), "v2 confined self");
        struct tunix_process_query_v2 forbidden{};
        forbidden.version = 2;
        forbidden.bytes = sizeof(forbidden);
        check(tunix_process_query_v2(&forbidden) == -1 && errno == EPERM,
              "v2 confined enumeration");
        _exit(0);
    }
    // Observe finalized usage before collection; querying must not reap it.
    tunix_process_info_v2 zombie;
    for (unsigned retry = 0;; ++retry) {
        zombie = sample(child);
        if (zombie.base.state == TU_PROCESS_ZOMBIE)
            break;
        check(retry < 100, "zombie deadline");
        sleep_interval();
    }
    check(zombie.user_ns && zombie.kernel_ns, "zombie retains CPU usage");
    auto final = sample(child);
    check(final.user_ns == zombie.user_ns && final.kernel_ns == zombie.kernel_ns,
          "zombie counters frozen");
    collect(child);

    const auto exec_child = fork();
    check(exec_child >= 0, "exec fork");
    if (!exec_child) {
        busy();
        auto saved = sample();
        int channel[2];
        check(!pipe(channel), "exec observation pipe");
        check(write(channel[1], &saved, sizeof(saved)) == sizeof(saved), "save exec counters");
        check(dup2(channel[0], 197) == 197, "exec inherited descriptor");
        close(channel[0]);
        close(channel[1]);
        char* arguments[] = {const_cast<char*>("child"), const_cast<char*>("accounting"), nullptr};
        char* environment[] = {nullptr};
        execve("/bin/child", arguments, environment);
        _exit(254);
    }
    collect(exec_child);
    for (unsigned command = 0; command < 3; ++command) {
        int output[2];
        check(!pipe(output), "utility output pipe");
        const auto tool = fork();
        check(tool >= 0, "utility fork");
        if (!tool) {
            close(output[0]);
            check(dup2(output[1], 1) == 1, "utility stdout");
            close(output[1]);
            char* ps[] = {const_cast<char*>("ps"), const_cast<char*>("-A"), nullptr};
            char* top[] = {const_cast<char*>("top"), const_cast<char*>("-b"),
                           const_cast<char*>("-n"), const_cast<char*>("2"), nullptr};
            char* bad[] = {const_cast<char*>("top"), const_cast<char*>("-n"),
                           const_cast<char*>("0"), nullptr};
            char* env[] = {nullptr};
            execve(command ? "/bin/top" : "/bin/ps", command == 2 ? bad : command ? top : ps, env);
            _exit(254);
        }
        close(output[1]);
        char text[8192];
        size_t used = 0;
        for (;;) {
            check(used + 1 < sizeof(text), "utility bounded output");
            const auto got = read(output[0], text + used, sizeof(text) - used - 1);
            check(got >= 0, "utility read");
            if (!got)
                break;
            used += got;
        }
        text[used] = 0;
        close(output[0]);
        int status;
        check(waitpid(tool, &status, 0) == tool && WIFEXITED(status) &&
                  WEXITSTATUS(status) == (command == 2 ? 2 : 0),
              "utility status");
        if (command != 2)
            check(strstr(text, "RSS-KiB") && strstr(text, "init") &&
                      (!command || strstr(text, "sample 2")),
                  "utility columns and samples");
    }
    print("userspace: native ps and batch top passed\n");
    print("userspace: CPU attribution, RSS, thread retirement and exec accounting passed\n");
}
