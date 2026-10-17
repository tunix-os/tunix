#include <pthread.h>
#include <semaphore.h>
#include <tunix/ipc.h>
#include <tunix/ring.h>
#include <tunix/sync.h>
#if TUNIX_PERF_TESTS
namespace {
constexpr unsigned samples = 9, warmup = 2, iterations = 128;

void check(bool ok) {
    if (!ok) {
        const char message[] = "ipc-bench: FAILED\n";
        write(2, message, sizeof(message) - 1);
        _exit(86);
    }
}

uint64_t now() {
    timespec time;
    check(!clock_gettime(CLOCK_MONOTONIC, &time));
    return uint64_t(time.tv_sec) * 1000000000 + time.tv_nsec;
}

void transfer(int fd, void* buffer, size_t bytes, bool output) {
    size_t done = 0;
    while (done < bytes) {
        const auto result = output ? write(fd, static_cast<char*>(buffer) + done, bytes - done)
                                   : read(fd, static_cast<char*>(buffer) + done, bytes - done);
        check(result > 0);
        done += size_t(result);
    }
}

struct Worker {
    int receive, send;
    unsigned bytes;
};

void* worker(void* pointer) {
    const auto test = *static_cast<Worker*>(pointer);
    alignas(8) char buffer[4096]{};
    for (unsigned sample = 0; sample < samples + warmup; ++sample)
        for (unsigned i = 0; i < iterations; ++i) {
            transfer(test.receive, buffer, test.bytes, false);
            transfer(test.send, buffer, test.bytes, true);
        }
    return nullptr;
}

void text(const char* value) {
    write(1, value, strlen(value));
}

void number(const char* key, uint64_t value) {
    text(key);
    char digits[24];
    unsigned used = 0;
    do {
        digits[used++] = char('0' + value % 10);
        value /= 10;
    } while (value);
    while (used)
        write(1, digits + --used, 1);
}

void run(bool pipe_mode, bool process, unsigned bytes) {
    int request[2], reply[2];
    if (pipe_mode) {
        check(!pipe(request) && !pipe(reply));
    } else {
        check(!tunix_channel_pair(request, 0));
        reply[0] = request[1];
        reply[1] = request[0];
    }
    // Uniform mapping: parent send/receive; worker receive/send.
    const int parent_send = pipe_mode ? request[1] : request[0];
    const int parent_receive = pipe_mode ? reply[0] : request[0];
    Worker context{pipe_mode ? request[0] : request[1], pipe_mode ? reply[1] : request[1], bytes};
    pid_t child = -1;
    pthread_t thread;
    if (process) {
        child = fork();
        check(child >= 0);
        if (!child) {
            close(parent_send);
            if (parent_receive != parent_send)
                close(parent_receive);
            worker(&context);
            _exit(0);
        }
        close(context.receive);
        if (context.send != context.receive)
            close(context.send);
    } else
        check(!pthread_create(&thread, nullptr, worker, &context));
    alignas(8) char buffer[4096]{};
    for (unsigned sample = 0; sample < samples + warmup; ++sample) {
        uint64_t latency[iterations];
        const auto begin = now();
        for (unsigned i = 0; i < iterations; ++i) {
            const auto start = now();
            transfer(parent_send, buffer, bytes, true);
            transfer(parent_receive, buffer, bytes, false);
            latency[i] = now() - start;
        }
        const auto elapsed = now() - begin;
        if (sample < warmup)
            continue;
        for (unsigned i = 1; i < iterations; ++i) {
            auto value = latency[i];
            unsigned j = i;
            while (j && latency[j - 1] > value) {
                latency[j] = latency[j - 1];
                --j;
            }
            latency[j] = value;
        }
        text("ipc-bench transport=");
        text(pipe_mode ? "pipe" : "channel");
        text(" domain=");
        text(process ? "process" : "thread");
        number(" bytes=", bytes);
        number(" sample=", sample - warmup);
        number(" roundtrips=", iterations);
        number(" ns=", elapsed);
        number(" p50_ns=", latency[iterations / 2]);
        number(" p95_ns=", latency[iterations * 95 / 100]);
        number(" p99_ns=", latency[iterations * 99 / 100]);
        number(" max_ns=", latency[iterations - 1]);
        text("\n");
    }
    if (process) {
        int status;
        check(waitpid(child, &status, 0) == child && status == 0);
    } else {
        check(!pthread_join(thread, nullptr));
        close(context.receive);
        if (context.send != context.receive)
            close(context.send);
    }
    close(parent_send);
    if (parent_receive != parent_send)
        close(parent_receive);
}

struct RingWorker {
    tunix_ring request, reply;
    unsigned bytes;
};

void* ring_worker(void* pointer) {
    auto& test = *static_cast<RingWorker*>(pointer);
    alignas(8) char buffer[4096]{};
    for (unsigned sample = 0; sample < samples + warmup; ++sample)
        for (unsigned i = 0; i < iterations; ++i) {
            check(tunix_ring_receive(&test.request, buffer, test.bytes, 0, nullptr) == test.bytes);
            check(tunix_ring_send(&test.reply, buffer, test.bytes, 0, nullptr) == test.bytes);
        }
    return nullptr;
}

void run_ring(bool process, unsigned bytes, int mode, const char* name) {
    check(!tunix_sync_set_wait(mode));
    const auto setup_begin = now();
    const size_t span = (tunix_ring_bytes(8, bytes) + 4095) & ~size_t(4095);
    const int fd = tunix_shm_create(span * 2, O_CLOEXEC);
    check(fd >= 0);
    auto* storage =
        static_cast<char*>(mmap(nullptr, span * 2, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0));
    check(storage != MAP_FAILED);
    RingWorker context{{}, {}, bytes};
    check(!tunix_ring_init(&context.request, storage, span, 8, bytes) &&
          !tunix_ring_init(&context.reply, storage + span, span, 8, bytes));
    // Populate reusable storage before sampling. Setup is reported separately.
    for (size_t offset = 0; offset < span * 2; offset += 4096)
        __atomic_fetch_add(storage + offset, 0, __ATOMIC_RELAXED);
    const auto setup_ns = now() - setup_begin;
    pid_t child = -1;
    pthread_t thread;
    if (process) {
        child = fork();
        check(child >= 0);
        if (!child) {
            ring_worker(&context);
            _exit(0);
        }
    } else
        check(!pthread_create(&thread, nullptr, ring_worker, &context));
    alignas(8) char buffer[4096]{};
    for (unsigned sample = 0; sample < samples + warmup; ++sample) {
        uint64_t latency[iterations];
        tunix_sync_stats stats{};
        tunix_sync_get_stats(&stats, 1);
        const auto begin = now();
        for (unsigned i = 0; i < iterations; ++i) {
            const auto start = now();
            check(tunix_ring_send(&context.request, buffer, bytes, 0, nullptr) == bytes &&
                  tunix_ring_receive(&context.reply, buffer, bytes, 0, nullptr) == bytes);
            latency[i] = now() - start;
        }
        const auto elapsed = now() - begin;
        tunix_sync_get_stats(&stats, 0);
        if (sample < warmup)
            continue;
        for (unsigned i = 1; i < iterations; ++i) {
            auto value = latency[i];
            unsigned j = i;
            while (j && latency[j - 1] > value) {
                latency[j] = latency[j - 1];
                --j;
            }
            latency[j] = value;
        }
        text("ipc-bench transport=");
        text(name);
        text(" domain=");
        text(process ? "process" : "thread");
        number(" bytes=", bytes);
        number(" sample=", sample - warmup);
        number(" roundtrips=", iterations);
        number(" ns=", elapsed);
        number(" p50_ns=", latency[iterations / 2]);
        number(" p95_ns=", latency[iterations * 95 / 100]);
        number(" p99_ns=", latency[iterations * 99 / 100]);
        number(" max_ns=", latency[iterations - 1]);
        number(" setup_ns=", setup_ns);
        number(" mapped_bytes=", span * 2);
        number(" parent_waits=", stats.waits);
        number(" parent_wakes=", stats.wakes);
        number(" parent_hardware_attempts=", stats.hardware_attempts);
        text("\n");
    }
    if (process) {
        int status;
        check(waitpid(child, &status, 0) == child && !status);
    } else
        check(!pthread_join(thread, nullptr));
    const auto cleanup = now();
    close(fd);
    check(!munmap(storage, span * 2));
    text("ipc-ring-cleanup transport=");
    text(name);
    number(" ns=", now() - cleanup);
    text("\n");
}

void throughput(bool rings, unsigned bytes, int mode, const char* name) {
    check(!tunix_sync_set_wait(mode));
    constexpr unsigned messages = 1024;
    int pair[2]{-1, -1}, object = -1;
    char* storage = nullptr;
    size_t span = 0;
    tunix_ring request{}, reply{};
    const auto setup_begin = now();
    if (rings) {
        span = (tunix_ring_bytes(64, bytes) + 4095) & ~size_t(4095);
        object = tunix_shm_create(span + 4096, O_CLOEXEC);
        check(object >= 0);
        storage = static_cast<char*>(
            mmap(nullptr, span + 4096, PROT_READ | PROT_WRITE, MAP_SHARED, object, 0));
        check(storage != MAP_FAILED && !tunix_ring_init(&request, storage, span, 64, bytes) &&
              !tunix_ring_init(&reply, storage + span, 4096, 2, 8));
        for (size_t offset = 0; offset < span + 4096; offset += 4096)
            __atomic_fetch_add(storage + offset, 0, __ATOMIC_RELAXED);
    } else
        check(!tunix_channel_pair(pair, 0));
    const auto setup_ns = now() - setup_begin;
    const auto child = fork();
    check(child >= 0);
    alignas(8) char buffer[4096]{};
    if (!child) {
        if (!rings)
            close(pair[0]);
        for (unsigned sample = 0; sample < samples + warmup; ++sample) {
            for (unsigned message = 0; message < messages; ++message) {
                if (rings)
                    check(tunix_ring_receive(&request, buffer, bytes, 0, nullptr) == bytes);
                else
                    transfer(pair[1], buffer, bytes, false);
                check(*reinterpret_cast<uint64_t*>(buffer) == message);
            }
            if (rings)
                check(tunix_ring_send(&reply, buffer, 8, 0, nullptr) == 8);
            else
                transfer(pair[1], buffer, 8, true);
        }
        _exit(0);
    }
    if (!rings)
        close(pair[1]);
    for (unsigned sample = 0; sample < samples + warmup; ++sample) {
        tunix_thread_stats before{}, after{};
        tunix_sync_stats waits{};
        check(!tunix_syscall6(TU_ARCH_PRCTL, TU_ARCH_THREAD_STATS, uintptr_t(&before), 0, 0, 0, 0));
        tunix_sync_get_stats(&waits, 1);
        const auto begin = now();
        for (unsigned message = 0; message < messages; ++message) {
            *reinterpret_cast<uint64_t*>(buffer) = message;
            if (rings)
                check(tunix_ring_send(&request, buffer, bytes, 0, nullptr) == bytes);
            else
                transfer(pair[0], buffer, bytes, true);
        }
        if (rings)
            check(tunix_ring_receive(&reply, buffer, 8, 0, nullptr) == 8);
        else
            transfer(pair[0], buffer, 8, false);
        const auto elapsed = now() - begin;
        check(!tunix_syscall6(TU_ARCH_PRCTL, TU_ARCH_THREAD_STATS, uintptr_t(&after), 0, 0, 0, 0));
        tunix_sync_get_stats(&waits, 0);
        if (sample < warmup)
            continue;
        text("ipc-throughput transport=");
        text(name);
        number(" bytes=", bytes);
        number(" sample=", sample - warmup);
        number(" messages=", messages);
        number(" ns=", elapsed);
        number(" setup_ns=", setup_ns);
        number(" mapped_bytes=", span ? span + 4096 : 0);
        number(" parent_waits=", waits.waits);
        number(" parent_wakes=", waits.wakes);
        number(" parent_scheduled_ns=", after.scheduled_ns - before.scheduled_ns);
        number(" parent_dispatches=", after.dispatches - before.dispatches);
        text("\n");
    }
    int status;
    check(waitpid(child, &status, 0) == child && !status);
    if (rings) {
        close(object);
        check(!munmap(storage, span + 4096));
    } else
        close(pair[0]);
}

struct FanRecord {
    uint64_t producer, sequence, started, payload[5];
};

struct Producer {
    int fd;
    unsigned id;
    sem_t ready, go, done;
    uint64_t elapsed;
};

void* produce(void* pointer) {
    auto& producer = *static_cast<Producer*>(pointer);
    for (unsigned sample = 0; sample < samples + warmup; ++sample) {
        check(!sem_post(&producer.ready) && !sem_wait(&producer.go));
        const auto begin = now();
        for (unsigned sequence = 0; sequence < 256; ++sequence) {
            FanRecord record{producer.id, sequence, now(), {}};
            for (auto& value : record.payload)
                value = (uint64_t(producer.id) << 32) | sequence;
            check(write(producer.fd, &record, sizeof(record)) == sizeof(record));
        }
        producer.elapsed = now() - begin;
        check(!sem_post(&producer.done));
    }
    return nullptr;
}

void fanin() {
    int pair[2];
    check(!tunix_channel_pair(pair, 0));
    Producer producers[4]{};
    pthread_t threads[4];
    for (unsigned i = 0; i < 4; ++i) {
        auto& producer = producers[i];
        producer.fd = pair[0];
        producer.id = i;
        check(!sem_init(&producer.ready, 0, 0) && !sem_init(&producer.go, 0, 0) &&
              !sem_init(&producer.done, 0, 0) &&
              !pthread_create(&threads[i], nullptr, produce, &producer));
    }
    for (unsigned sample = 0; sample < samples + warmup; ++sample) {
        for (auto& producer : producers)
            check(!sem_wait(&producer.ready));
        unsigned next[4]{};
        uint64_t latency[1024];
        const auto begin = now();
        for (auto& producer : producers)
            check(!sem_post(&producer.go));
        for (unsigned i = 0; i < 1024; ++i) {
            FanRecord record;
            check(read(pair[1], &record, sizeof(record)) == sizeof(record));
            latency[i] = now() - record.started;
            check(record.producer < 4 && record.sequence == next[record.producer]++);
            for (auto value : record.payload)
                check(value == (record.producer << 32 | record.sequence));
        }
        const auto elapsed = now() - begin;
        uint64_t fastest = UINT64_MAX, slowest = 0;
        for (auto& producer : producers) {
            check(!sem_wait(&producer.done));
            if (producer.elapsed < fastest)
                fastest = producer.elapsed;
            if (producer.elapsed > slowest)
                slowest = producer.elapsed;
        }
        if (sample < warmup)
            continue;
        for (unsigned i = 1; i < 1024; ++i) {
            auto value = latency[i];
            unsigned j = i;
            while (j && latency[j - 1] > value) {
                latency[j] = latency[j - 1];
                --j;
            }
            latency[j] = value;
        }
        text("ipc-fanin transport=channel producers=4 bytes=64");
        number(" sample=", sample - warmup);
        number(" messages=", 1024);
        number(" ns=", elapsed);
        number(" p50_ns=", latency[512]);
        number(" p95_ns=", latency[1024 * 95 / 100]);
        number(" p99_ns=", latency[1024 * 99 / 100]);
        number(" fastest_producer_ns=", fastest);
        number(" slowest_producer_ns=", slowest);
        text("\n");
    }
    for (unsigned i = 0; i < 4; ++i) {
        check(!pthread_join(threads[i], nullptr) && !sem_destroy(&producers[i].ready) &&
              !sem_destroy(&producers[i].go) && !sem_destroy(&producers[i].done));
    }
    close(pair[0]);
    close(pair[1]);
}

void rights_benchmark() {
    int pair[2];
    check(!socketpair(AF_UNIX, SOCK_SEQPACKET, 0, pair));
    const int source = open("/dev/null", O_RDONLY | O_CLOEXEC);
    check(source >= 0);
    const auto child = fork();
    check(child >= 0);
    char payload[16]{};
    alignas(cmsghdr) char control[CMSG_SPACE(sizeof(int))]{};
    iovec vector{payload, sizeof(payload)};
    if (!child) {
        close(pair[0]);
        close(source);
        for (unsigned sample = 0; sample < samples + warmup; ++sample)
            for (unsigned i = 0; i < iterations; ++i) {
                msghdr message{};
                message.msg_iov = &vector;
                message.msg_iovlen = 1;
                message.msg_control = control;
                message.msg_controllen = sizeof(control);
                check(recvmsg(pair[1], &message, MSG_CMSG_CLOEXEC) == sizeof(payload));
                auto* header = CMSG_FIRSTHDR(&message);
                check(header && header->cmsg_type == SCM_RIGHTS);
                int received;
                memcpy(&received, CMSG_DATA(header), sizeof(received));
                check(!close(received) &&
                      send(pair[1], payload, sizeof(payload), MSG_NOSIGNAL) == sizeof(payload));
            }
        _exit(0);
    }
    close(pair[1]);
    msghdr message{};
    message.msg_iov = &vector;
    message.msg_iovlen = 1;
    message.msg_control = control;
    message.msg_controllen = sizeof(control);
    auto* header = CMSG_FIRSTHDR(&message);
    header->cmsg_level = SOL_SOCKET;
    header->cmsg_type = SCM_RIGHTS;
    header->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(header), &source, sizeof(source));
    for (unsigned sample = 0; sample < samples + warmup; ++sample) {
        uint64_t latency[iterations];
        const auto begin = now();
        for (unsigned i = 0; i < iterations; ++i) {
            const auto start = now();
            check(sendmsg(pair[0], &message, MSG_NOSIGNAL) == sizeof(payload) &&
                  recv(pair[0], payload, sizeof(payload), 0) == sizeof(payload));
            latency[i] = now() - start;
        }
        const auto elapsed = now() - begin;
        if (sample < warmup)
            continue;
        for (unsigned i = 1; i < iterations; ++i) {
            const auto value = latency[i];
            unsigned j = i;
            while (j && latency[j - 1] > value) {
                latency[j] = latency[j - 1];
                --j;
            }
            latency[j] = value;
        }
        text("ipc-bench transport=rights domain=process bytes=16");
        number(" sample=", sample - warmup);
        number(" roundtrips=", iterations);
        number(" ns=", elapsed);
        number(" p50_ns=", latency[iterations / 2]);
        number(" p95_ns=", latency[iterations * 95 / 100]);
        number(" p99_ns=", latency[iterations * 99 / 100]);
        number(" max_ns=", latency[iterations - 1]);
        text("\n");
    }
    int status;
    check(waitpid(child, &status, 0) == child && !status);
    close(pair[0]);
    close(source);
}

}

extern "C" void ipc_benchmarks() {
    // The host runner may pause QEMU here to place helpers created during boot.
    // It rejects a missed window; no measured interval includes this delay.
    text("ipc-bench: placement checkpoint\n");
    timespec placement_delay{1, 0};
    check(!nanosleep(&placement_delay, nullptr));
    text("ipc-bench-config samples=9 warmup=2 iterations=128\n");
    const unsigned sizes[] = {16, 64, 256, 4096};
    for (unsigned pipe_mode = 0; pipe_mode < 2; ++pipe_mode)
        for (unsigned process = 0; process < 2; ++process)
            for (auto bytes : sizes)
                run(pipe_mode, process, bytes);
    const int modes[] = {TUNIX_SYNC_PARK, TUNIX_SYNC_PAUSE, TUNIX_SYNC_AUTO};
    const char* names[] = {"ring-park", "ring-pause", "ring-auto"};
    for (unsigned mode = 0; mode < 3; ++mode)
        for (unsigned process = 0; process < 2; ++process)
            for (auto bytes : sizes)
                run_ring(process, bytes, modes[mode], names[mode]);
    const unsigned bulk_sizes[] = {64, 4096};
    for (unsigned bytes : bulk_sizes) {
        throughput(false, bytes, TUNIX_SYNC_AUTO, "channel");
        throughput(true, bytes, TUNIX_SYNC_PARK, "ring-park");
        throughput(true, bytes, TUNIX_SYNC_AUTO, "ring-auto");
    }
    check(!tunix_sync_set_wait(TUNIX_SYNC_AUTO));
    fanin();
    rights_benchmark();
    text("userspace: IPC benchmarks passed\n");
}
#endif
