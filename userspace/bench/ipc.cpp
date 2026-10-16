#include <pthread.h>
#include <tunix/ipc.h>
#if TUNIX_PERF_TESTS
namespace {
constexpr unsigned samples = 9, warmup = 2, iterations = 128;

struct Test {
    int fd;
    unsigned bytes;
};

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
    char buffer[4096]{};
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
    char buffer[4096]{};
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
}

extern "C" void ipc_benchmarks() {
    text("ipc-bench-config samples=9 warmup=2 iterations=128\n");
    const unsigned sizes[] = {16, 64, 256, 4096};
    for (unsigned pipe_mode = 0; pipe_mode < 2; ++pipe_mode)
        for (unsigned process = 0; process < 2; ++process)
            for (auto bytes : sizes)
                run(pipe_mode, process, bytes);
    text("userspace: IPC benchmarks passed\n");
}
#endif
