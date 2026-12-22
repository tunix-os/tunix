#include <tunix/cpu_features.h>
#include <kernel/random.hpp>
#include <kernel/fortuna.hpp>
#include <kernel/clock.hpp>
#include <kernel/poll.hpp>
#include <kernel/debug.hpp>
#include <kernel/xstate.hpp>
#include <kernel/preempt.hpp>
#include <kernel/smp.hpp>
#include "../proc/user_internal.hpp"

namespace kernel::random {
namespace {
constinit crypto::Fortuna generator;
constinit SpinLock mutex;
constinit thread::WaitQueue seeded_queue;
constinit ipc::PollSource poll_source;
bool published = false;
bool has_seed = false, has_random = false;
unsigned seed_bytes = 0, event_number = 0;
crypto::Stream accelerated = nullptr;
uint8_t* state_images = nullptr;
size_t state_stride = 0;

bool hardware_word(bool seed, uint64_t& value) {
    for (unsigned attempt = 0; attempt < 32; ++attempt) {
        unsigned char success;
        if (seed)
            asm volatile("rdseed %0; setc %1" : "=r"(value), "=qm"(success) : : "cc");
        else
            asm volatile("rdrand %0; setc %1" : "=r"(value), "=qm"(success) : : "cc");
        if (success)
            return true;
        asm volatile("pause");
    }
    value = 0;
    return false;
}

void collect() {
    uint64_t material[8]{};
    unsigned count = 0;
    if (has_seed || has_random) {
        for (; count < 8; ++count)
            if (!hardware_word(has_seed, material[count]))
                break;
    }
    bool changed;
    {
        LockedIrq guard(mutex);
        // The initial 64 bytes come from successful RDSEED calls, or from
        // RDRAND when RDSEED is absent (explicitly approved hardware trust).
        // Supplemental input never contributes to this admission counter.
        if (count) {
            seed_bytes = seed_bytes + count * 8 > 64 ? 64 : seed_bytes + count * 8;
            generator.event(0, clock::now(), material, count * 8);
            generator.event(1 + event_number++ % 31, clock::now(), material, count * 8);
        }
        if (has_random && hardware_word(false, material[0]))
            generator.event(event_number++ % 32, clock::now(), material, 8);
        const auto timing = clock::tsc();
        generator.event(event_number++ % 32, clock::now(), &timing, sizeof(timing));
        // Existing readable descriptors need no wakeup for an ordinary reseed.
        changed = generator.reseed(clock::now(), seed_bytes >= 64) &&
                  !__atomic_load_n(&published, __ATOMIC_RELAXED);
        if (changed)
            __atomic_store_n(&published, true, __ATOMIC_RELEASE);
    }
    crypto::wipe(material, sizeof(material));
    if (changed) {
        seeded_queue.wake_all();
        poll_source.notify();
    }
}

void collector(void*) {
    for (;;) {
        thread::sleep_until(clock::now() + 100000000);
        collect();
    }
}

// The caller supplies resident kernel storage. Interrupt handlers remain GPR-only
// or explicitly save SIMD state; preemption is disabled only for this short chunk.
void generate(const crypto::FortunaOutput& ticket, uint8_t* output, size_t count) {
    if (!accelerated || count < 2048) {
        crypto::chacha_scalar(ticket.key, ticket.counter, output, count);
        return;
    }
    // Borrow this CPU's slot until the original state has been restored and
    // wiped. Interrupt callers use scalar code, including nested interrupts.
    preempt::Guard guard;
    const auto& cpu = x86::current_cpu();
    if (cpu.interrupt_depth) {
        crypto::chacha_scalar(ticket.key, ticket.counter, output, count);
        return;
    }
    auto* state = state_images + state_stride * cpu.id.value;
    x86_xstate_save_full(state);
    accelerated(ticket.key, ticket.counter, output, count);
    x86_xstate_restore(state);
    crypto::wipe(state, state_stride);
}

long device_read(vfs::File& file, vfs::Transfer& transfer, size_t count) {
    return read(transfer, count, __atomic_load_n(&file.flags, __ATOMIC_ACQUIRE) & TU_O_NONBLOCK);
}

long device_write(vfs::File&, vfs::Transfer& transfer, size_t count) {
    uint8_t input[256];
    size_t done = 0;
    while (done < count) {
        const auto part = count - done < sizeof(input) ? count - done : sizeof(input);
        if (!transfer.in(transfer.context, done, input, part)) {
            crypto::wipe(input, sizeof(input));
            return done ? long(done) : -TU_EFAULT;
        }
        {
            LockedIrq guard(mutex);
            generator.event(event_number++ % 32, clock::now(), input, part);
        }
        crypto::wipe(input, sizeof(input));
        done += part;
        if (thread::interruption_pending())
            break;
    }
    return long(done);
}

unsigned device_ready(vfs::File& file) {
    const auto mode = __atomic_load_n(&file.flags, __ATOMIC_ACQUIRE) & TU_O_ACCMODE;
    return (mode != TU_O_RDONLY ? TU_POLLOUT : 0) |
           (mode != TU_O_WRONLY && ready() ? TU_POLLIN : 0);
}

ipc::PollSource* device_source(vfs::File&) {
    return &poll_source;
}
}

bool ready() {
    return __atomic_load_n(&published, __ATOMIC_ACQUIRE);
}

bool wait_initial_seed() {
    if (ready())
        return true;
    if (!has_seed && !has_random)
        return false;
    // Allow ten normal 100 ms collection intervals. A broken entropy
    // provider should fail boot visibly instead of hanging before init.
    return seeded_queue.wait([](void*) { return ready(); }, nullptr,
                             clock::now() + 1000000000ull) == thread::WaitResult::ready;
}

bool initialize() {
    uint32_t a, b, c, d;
    asm volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(1), "c"(0));
    has_random = c & (1u << 30);
    asm volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(7), "c"(0));
    has_seed = b & (1u << 18);
    generator.initialize();
    // Select only the admitted common xstate capability set.
    if (x86::xstate::userspace_features() & TU_CPU_AVX2)
        accelerated = crypto::chacha_avx2;
    if (x86::xstate::userspace_features() & TU_CPU_AVX512)
        accelerated = crypto::chacha_avx512;
    if (accelerated) {
        state_stride = (x86::xstate::bytes() + 63) & ~size_t(63);
        const auto cpus = smp::online_count();
        if (cpus <= SIZE_MAX / state_stride) {
            state_images = static_cast<uint8_t*>(memory::allocate(state_stride * cpus, 64));
            if (state_images)
                crypto::wipe(state_images, state_stride * cpus);
        }
        if (!state_images)
            accelerated = nullptr;
    }
    collect();
    auto* worker = thread::create(collector, nullptr, x86::current_cpu().id);
    if (!worker)
        return false;
    thread::release(*worker);
    KLOG(info, "random", "Fortuna RDSEED=%u RDRAND=%u fallback=%u seeded=%u", unsigned(has_seed),
         unsigned(has_random), unsigned(!has_seed && has_random), unsigned(ready()));
    return true;
}

bool bytes(void* destination, size_t count) {
    if (!ready() || count > 4096)
        return false;
    if (!count)
        return true;
    crypto::FortunaOutput ticket;
    bool ok;
    {
        LockedIrq guard(mutex);
        ok = generator.reserve(count, ticket);
    }
    if (!ok)
        return false;
    generate(ticket, static_cast<uint8_t*>(destination), count);
    crypto::wipe(&ticket, sizeof(ticket));
    return true;
}

long read(vfs::Transfer& transfer, size_t count, bool nonblocking) {
    if (count > INT64_MAX)
        return -TU_EINVAL;
    if (!count)
        return 0;
    if (!ready()) {
        if (nonblocking)
            return -TU_EAGAIN;
        user::InterruptWait registration(seeded_queue);
        const auto result =
            seeded_queue.wait([](void*) { return ready(); }, nullptr, UINT64_MAX, true);
        if (result == thread::WaitResult::interrupted)
            return -TU_EINTR;
        if (result != thread::WaitResult::ready)
            return -TU_EIO;
    }
    uint8_t output[4096];
    size_t done = 0;
    while (done < count) {
        const auto part = count - done < sizeof(output) ? count - done : sizeof(output);
        if (!bytes(output, part)) {
            crypto::wipe(output, sizeof(output));
            return done ? long(done) : -TU_EIO;
        }
        const bool copied = transfer.out(transfer.context, done, output, part);
        crypto::wipe(output, sizeof(output));
        if (!copied)
            return done ? long(done) : -TU_EFAULT;
        done += part;
        if (count > 256 && thread::interruption_pending())
            break;
    }
    return long(done);
}

const vfs::Operations operations{.read = device_read,
                                 .write = device_write,
                                 .ioctl = nullptr,
                                 .release = nullptr,
                                 .ready = device_ready,
                                 .source = device_source};
}
