// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <tunix/ipc.h>
#include <tunix/capability.h>
#include <sys/socket.h>
#include <sys/resource.h>
#include <sys/mman.h>
#include <fcntl.h>
#include <pthread.h>
#if TUNIX_SELF_TESTS
namespace {
void check(bool ok, const char* text) {
    if (!ok) {
        write(2, "shared: FAILED ", 15);
        write(2, text, strlen(text));
        write(2, "\n", 1);
        _exit(91);
    }
}

int pass_and_close(int descriptor) {
    int sockets[2];
    check(!socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sockets), "shared handle transport");
    alignas(cmsghdr) unsigned char control[CMSG_SPACE(sizeof(int))]{};
    msghdr message{};
    message.msg_control = control;
    message.msg_controllen = sizeof(control);
    auto* header = CMSG_FIRSTHDR(&message);
    header->cmsg_len = CMSG_LEN(sizeof(int));
    header->cmsg_level = SOL_SOCKET;
    header->cmsg_type = SCM_RIGHTS;
    memcpy(CMSG_DATA(header), &descriptor, sizeof(descriptor));
    check(sendmsg(sockets[0], &message, 0) == 0, "transfer shared leaf object");
    close(descriptor);
    check(recvmsg(sockets[1], &message, MSG_CMSG_CLOEXEC) == 0 && !(message.msg_flags & MSG_CTRUNC),
          "receive shared leaf object");
    int received;
    memcpy(&received, CMSG_DATA(CMSG_FIRSTHDR(&message)), sizeof(received));
    close(sockets[0]);
    close(sockets[1]);
    return received;
}

void memfd_read_windows() {
    // Cross multiple resident windows with different alignment on the two sides.
    // Leave a hole between initialized data and EOF to exercise the transition
    // from the pinned path to normal, faultable I/O without replaying a prefix.
    constexpr size_t prefix = 39 * 4096;
    constexpr size_t bytes = prefix + 8192;
    constexpr unsigned rw = PROT_READ | PROT_WRITE;
    auto* arena =
        static_cast<uint8_t*>(mmap(nullptr, 2 * bytes, rw, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    const auto fd = memfd_create("read-window", MFD_CLOEXEC);
    check(arena != MAP_FAILED && fd >= 0, "memfd read windows");
    auto* output = arena + bytes;
    for (size_t i = 0; i < prefix; ++i)
        arena[i] = uint8_t(i + (i >> 12));
    memset(output, 0x55, bytes);
    check(write(fd, arena, prefix) == ssize_t(prefix) && !ftruncate(fd, bytes),
          "memfd multi-window initialization");
    check(pread(fd, output + 3, bytes - 3, 17) == ssize_t(bytes - 17) &&
              !memcmp(output + 3, arena + 17, bytes - 17) && output[2] == 0x55 &&
              output[bytes - 14] == 0x55,
          "memfd unaligned read, sparse tail and exact EOF");
    check(!mprotect(output + 32 * 4096, 4096, PROT_NONE) &&
              pread(fd, output, prefix, 0) == 32 * 4096 && !memcmp(output, arena, 32 * 4096) &&
              pread(fd, output + 32 * 4096, 4096, 0) == -1 && errno == EFAULT,
          "memfd inaccessible destination preserves prefix");
    check(!munmap(arena, 2 * bytes) && !ftruncate(fd, 0) && !close(fd),
          "memfd read windows release source pins");
}

void memfd_tests() {
    constexpr unsigned rw = PROT_READ | PROT_WRITE;
    char name[251];
    memset(name, 'x', sizeof(name));
    name[250] = 0;
    check(memfd_create(name, 0) == -1 && errno == EINVAL, "long memfd label");
    name[249] = 0;
    auto fd = memfd_create(name, 0);
    check(fd >= 0 && fcntl(fd, F_GET_SEALS) == F_SEAL_SEAL &&
              fcntl(fd, F_ADD_SEALS, F_SEAL_GROW) == -1 && errno == EPERM,
          "memfd default seal");
    close(fd);
    fd = memfd_create("renderer/pool", MFD_CLOEXEC | MFD_ALLOW_SEALING);
    check(fd >= 0 && fcntl(fd, F_GETFD) == FD_CLOEXEC && !fcntl(fd, F_GET_SEALS),
          "empty sealable memfd");
    constexpr char bytes[] = "01234567";
    check(write(fd, bytes, 8) == 8 && pwrite(fd, bytes, 8, 4094) == 8 &&
              lseek(fd, 0, SEEK_CUR) == 8 && lseek(fd, 0, SEEK_END) == 4102,
          "byte I/O and positioned cross-page extension");
    auto* live = static_cast<uint8_t*>(mmap(nullptr, 8192, rw, MAP_SHARED, fd, 0));
    auto* clone = static_cast<uint8_t*>(mmap(nullptr, 8192, rw, MAP_PRIVATE, fd, 0));
    check(live != MAP_FAILED && clone != MAP_FAILED && !memcmp(live + 4094, bytes, 8) &&
              !live[2000] && clone[4095] == '1',
          "memfd fault aliases");
    clone[4095] = 'x';
    live[4095] = 'z';
    char c;
    check(clone[4095] == 'x' && pread(fd, &c, 1, 4095) == 1 && c == 'z',
          "private writer COW and shared visibility");
    check(!ftruncate(fd, 4096) && !ftruncate(fd, 8192) && !live[4096], "memfd shrink and regrowth");
    check(!fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_FUTURE_WRITE) && ftruncate(fd, 1) == -1 &&
              errno == EPERM && fcntl(fd, F_ADD_SEALS, F_SEAL_WRITE) == -1 && errno == EBUSY,
          "future seal retains admitted writer");
    fd = pass_and_close(fd);
    check(mmap(nullptr, 4096, rw, MAP_SHARED, fd, 0) == MAP_FAILED && errno == EPERM &&
              write(fd, bytes, 8) == -1 && errno == EPERM,
          "new writes are sealed");
    live[0] = 71;
    check(!munmap(live, 8192) && !fcntl(fd, F_ADD_SEALS, F_SEAL_WRITE) &&
              pread(fd, &c, 1, 0) == 1 && c == 71,
          "write seal after retirement");
    check(!ftruncate(fd, 12288) && !fcntl(fd, F_ADD_SEALS, F_SEAL_GROW | F_SEAL_SEAL) &&
              ftruncate(fd, 16384) == -1 && errno == EPERM &&
              fcntl(fd, F_GET_SEALS) ==
                  (F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL | F_SEAL_WRITE | F_SEAL_FUTURE_WRITE),
          "separate memfd size seals survive descriptor transfer");
    auto* copied = static_cast<uint8_t*>(mmap(nullptr, 4096, rw, MAP_PRIVATE, fd, 0));
    check(copied != MAP_FAILED, "sealed private copy");
    copied[0] = 4;
    check(pread(fd, &c, 1, 0) == 1 && c == 71, "sealed private write isolation");
    check(!munmap(copied, 4096) && !munmap(clone, 8192) && !close(fd), "memfd cleanup");
}

void wait_value(uint32_t* word, uint32_t value) {
    while (__atomic_load_n(word, __ATOMIC_ACQUIRE) != value) {
        const auto observed = __atomic_load_n(word, __ATOMIC_ACQUIRE);
        if (observed == value)
            break;
        const timespec timeout{2, 0};
        const int result = futex(word, TU_FUTEX_WAIT, observed, &timeout);
        check(!result || errno == EAGAIN || errno == EINTR, "shared futex wait");
    }
}

void publish(uint32_t* word, uint32_t value) {
    __atomic_store_n(word, value, __ATOMIC_RELEASE);
    check(futex(word, TU_FUTEX_WAKE, 1, nullptr) >= 0, "shared futex wake");
}

struct Waiter {
    uint32_t* word;
    unsigned ready = 0;
    int result = -1;
};

void* wait_remapped(void* pointer) {
    auto& waiter = *static_cast<Waiter*>(pointer);
    __atomic_store_n(&waiter.ready, 1u, __ATOMIC_RELEASE);
    const timespec timeout{2, 0};
    waiter.result = futex(waiter.word, TU_FUTEX_WAIT, 0, &timeout);
    return nullptr;
}
}

extern "C" void shared_memory_tests() {
    memfd_tests();
    memfd_read_windows();
    check(tunix_shm_create(1, 0) == -1 && errno == EINVAL, "shared size alignment");
    const int object = tunix_shm_create(8192, O_CLOEXEC);
    check(object >= 0, "shared object creation");
    struct stat information;
    check(!fstat(object, &information) && information.st_size == 8192, "shared size metadata");
    auto* first =
        static_cast<uint32_t*>(mmap(nullptr, 8192, PROT_READ | PROT_WRITE, MAP_SHARED, object, 0));
    auto* second =
        static_cast<uint32_t*>(mmap(nullptr, 8192, PROT_READ | PROT_WRITE, MAP_SHARED, object, 0));
    check(first != MAP_FAILED && second != MAP_FAILED && first != second, "shared aliases");
    check(!first[0] && !second[0], "shared zero fill");
    auto* wide = reinterpret_cast<uint64_t*>(first + 4);
    __atomic_store_n(wide, uint64_t(1) << 32, __ATOMIC_RELEASE);
    check(tunix_syscall6(TU_FUTEX, uintptr_t(wide), TU_FUTEX_WAIT64, 0, 0, 0, 0) == -EAGAIN,
          "wide futex compares high bits");
    check(tunix_syscall6(TU_FUTEX, uintptr_t(wide) + 4, TU_FUTEX_WAIT64, 0, 0, 0, 0) == -EINVAL,
          "wide futex alignment");
    check(tunix_shm_add_seals(object, TU_SHM_SEAL_WRITE) == -1 && errno == EBUSY,
          "write seal rejects writable aliases");
    const pid_t child = fork();
    check(child >= 0, "shared fork");
    if (!child) {
        check(!munmap(first, 8192) && !munmap(second, 8192), "child removes inherited aliases");
        auto* mapped = static_cast<uint32_t*>(mmap(reinterpret_cast<void*>(0x6000000000ull), 8192,
                                                   PROT_READ | PROT_WRITE, MAP_SHARED, object, 0));
        check(mapped != MAP_FAILED && mapped != first && mapped != second, "different process VA");
        for (uint32_t i = 1; i <= 64; ++i) {
            wait_value(mapped, i);
            publish(mapped + 1, i);
        }
        mapped[1024] = 0xabcdef;
        check(!munmap(mapped, 8192), "child shared unmap");
        _exit(0);
    }
    for (uint32_t i = 1; i <= 64; ++i) {
        publish(first, i);
        wait_value(second + 1, i);
    }
    int status;
    check(waitpid(child, &status, 0) == child && status == 0, "shared child completion");
    check(first[1024] == 0xabcdef && second[1024] == 0xabcdef, "fork demand pages stay shared");
    check(!mprotect(second, 4096, PROT_READ) && !mprotect(second, 4096, PROT_READ | PROT_WRITE),
          "shared protection cycle");
    second[3] = 77;
    check(first[3] == 77, "mprotect does not introduce COW");
    Waiter waiter{first + 2};
    pthread_t thread;
    check(!pthread_create(&thread, nullptr, wait_remapped, &waiter), "remap waiter");
    while (!__atomic_load_n(&waiter.ready, __ATOMIC_ACQUIRE))
        sched_yield();
    const timespec settle{0, 10000000};
    nanosleep(&settle, nullptr);
    check(!munmap(first, 8192), "unmap admitting VA");
    auto* replacement = static_cast<uint32_t*>(
        mmap(first, 8192, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    check(replacement == first, "reuse original VA for unrelated storage");
    replacement[2] = 999;
    __atomic_store_n(second + 2, 1u, __ATOMIC_RELEASE);
    check(futex(second + 2, TU_FUTEX_WAKE, 1, nullptr) == 1, "wake retained object identity");
    check(!pthread_join(thread, nullptr) && waiter.result == 0, "shared wait survives VA reuse");
    check(!munmap(replacement, 8192), "replacement unmap");
    check(!munmap(second, 4096), "partial shared unmap");
    check(tunix_shm_add_seals(object, TU_SHM_SEAL_WRITE) == -1 && errno == EBUSY,
          "split retains write lease");
    check(!munmap(second + 1024, 4096), "remaining shared unmap");

    const int readonly = dup(object);
    check(readonly >= 0 && !tunix_fd_rights_limit(readonly, TU_RIGHT_MAP_READ | TU_RIGHT_STAT |
                                                                TU_RIGHT_TRANSFER),
          "read-only delegation");
    check(mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, readonly, 0) == MAP_FAILED &&
              errno == EACCES,
          "map authority enforcement");
    auto* read_view =
        static_cast<uint32_t*>(mmap(nullptr, 8192, PROT_READ, MAP_SHARED, readonly, 0));
    check(read_view != MAP_FAILED && read_view[1024] == 0xabcdef, "read-only object mapping");
    check(mprotect(read_view, 4096, PROT_READ | PROT_WRITE) == -1 && errno == EACCES,
          "mprotect cannot regain delegated rights");
    check(!tunix_shm_add_seals(object, TU_SHM_SEAL_WRITE) &&
              !tunix_shm_add_seals(object, TU_SHM_SEAL_SEAL) &&
              tunix_shm_get_seals(object) == (TU_SHM_SEAL_WRITE | TU_SHM_SEAL_SEAL),
          "seal immutable data");
    check(mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, object, 0) == MAP_FAILED &&
              errno == EPERM,
          "sealed object rejects write mappings");
    auto* sealed = static_cast<uint32_t*>(mmap(nullptr, 4096, PROT_READ, MAP_SHARED, object, 4096));
    check(sealed != MAP_FAILED && sealed[0] == 0xabcdef, "sealed offset mapping");
    check(mprotect(sealed, 4096, PROT_READ | PROT_WRITE) == -1 && errno == EACCES,
          "sealed read mapping cannot become writable");
    check(mmap(nullptr, 4096, PROT_EXEC, MAP_SHARED, object, 0) == MAP_FAILED,
          "shared objects are non-executable");

    const auto received = pass_and_close(readonly);
    auto* passed =
        static_cast<uint32_t*>(mmap(nullptr, 4096, PROT_READ, MAP_SHARED, received, 4096));
    check(passed != MAP_FAILED && passed[0] == 0xabcdef, "map transferred object");
    close(received);
    close(object);
    check(passed[0] == 0xabcdef && read_view[1024] == 0xabcdef, "mappings outlive descriptors");
    check(!munmap(passed, 4096) && !munmap(sealed, 4096) && !munmap(read_view, 8192),
          "shared reclamation");
    rlimit prior{};
    const rlimit expanded{2048, 2048};
    check(!getrlimit(RLIMIT_NOFILE, &prior) && !setrlimit(RLIMIT_NOFILE, &expanded),
          "expand descriptor admission for shared object stress");
    int many[1056];
    for (auto& fd : many) {
        fd = tunix_shm_create(4096, 0);
        check(fd >= 0, "wired objects follow backing credit and descriptor admission");
    }
    for (auto fd : many)
        close(fd);
    check(!setrlimit(RLIMIT_NOFILE, &prior), "restore descriptor ceiling");
    constexpr size_t large_bytes = 32 * 1024 * 1024;
    const int large = tunix_shm_create(large_bytes, O_CLOEXEC);
    check(large >= 0, "wired object exceeds the old 16-MiB limit");
    auto* tail = static_cast<uint8_t*>(
        mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, large, large_bytes - 4096));
    check(tail != MAP_FAILED && !*tail, "sparse high wired offset");
    *tail = 7;
    check(!close(large) && *tail == 7 && !munmap(tail, 4096), "last wired mapping retires");
    const char done[] = "userspace: shared memory/futex/seals passed\n";
    write(1, done, sizeof(done) - 1);
}
#endif
