// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "user_internal.hpp"
#include <kernel/log.hpp>
#include <kernel/log_ring.hpp>
#include <kernel/format.hpp>
#include <kernel/clock.hpp>
#include <kernel/owned_array.hpp>
#include <kernel/smp.hpp>
#include <kernel/memory.hpp>
#include <kernel/debug.hpp>
#include <kernel/console.hpp>
#include <tunix/log_style.hpp>
#include <new>
#if TUNIX_HARDWARE_SURVEY
#include <kernel/diagnostic_log.hpp>

namespace kernel::diagnostic {
extern BootLog transcript;
}
#endif

namespace kernel::logging {
namespace {
constexpr unsigned default_records = 128;
tunix_log_record early_records[default_records];
constinit Ring early_ring{early_records, default_records};
constinit OwnedArray<Ring> cpu_rings;
constinit OwnedArray<tunix_log_record> cpu_records;
unsigned ring_count = 1;

Ring& ring(unsigned index) {
    return index ? cpu_rings[index - 1] : early_ring;
}

constinit OwnedArray<End> worker_ends;
constinit ipc::PollSource events;
constinit thread::WaitQueue changed, observers;
unsigned followers = 0;
bool initialized = false;

#if TUNIX_LOG_MIRROR
// The console consumes the same records as dmesg, with an independent cursor.
// This flag is internal to the ring and the read ABI always clears it.
constexpr uint32_t deferred_console = 1;
constinit OwnedArray<Cursor> console_cursors;
bool console_pending = false;

bool mirror_deferred() {
    bool remaining = false;
    for (unsigned i = 0; i < ring_count; ++i) {
        auto& source = ring(i);
        auto& cursor = console_cursors[i];
        const auto end = source.deferred_end(cursor);
        // Bound each pass, including scans over synchronously printed records.
        for (unsigned count = 0; count < 64 && source.ready(cursor, end); ++count) {
            tunix_log_record message;
            Cursor next;
            Read result;
            {
                x86::IrqGuard guard;
                result = source.read(cursor, end, message, next);
            }
            if (result != Read::record)
                break;
            cursor = next;
            if (message.reserved != deferred_console)
                continue;

            char component[TU_LOG_COMPONENT_BYTES + 1];
            char body[TU_LOG_TEXT_BYTES + 1];
            __builtin_memcpy(component, message.component, message.component_bytes);
            __builtin_memcpy(body, message.text, message.text_bytes);
            component[message.component_bytes] = 0;
            body[message.text_bytes] = 0;
            console::Record console_record;
            const auto& style = tunix::log_style::levels[message.level];
            console::write(style.tag, console::Color(style.foreground));
            console_record.printf(" cpu=%u %s: %s\n", uint64_t(message.cpu), component, body);
        }
        remaining |= source.ready(cursor, end);
    }
    return remaining;
}
#endif

struct Reader {
    SpinLock lock;
    OwnedArray<Cursor> cursor;
    OwnedArray<End> limit;
    unsigned next = 0;
    bool follow = false;
};

bool privileged() {
    return user::credentials(*user::current_task()->process).user.effective == 0;
}

void notify() {
    changed.wake_all();
    events.notify();
}

void worker(void*) {
    thread::verify_migratable_worker("log");
    auto& last = worker_ends;
#if TUNIX_LOG_TEST
    unsigned ticks = 0;
#endif
    for (;;) {
        observers.wait(
            [](void*) {
#if TUNIX_LOG_MIRROR
                if (__atomic_load_n(&console_pending, __ATOMIC_ACQUIRE))
                    return true;
#endif
                return __atomic_load_n(&followers, __ATOMIC_ACQUIRE) != 0;
            },
            nullptr);
#if TUNIX_LOG_MIRROR
        if (__atomic_exchange_n(&console_pending, false, __ATOMIC_ACQ_REL) && mirror_deferred())
            __atomic_store_n(&console_pending, true, __ATOMIC_RELEASE);
#endif
        if (!__atomic_load_n(&followers, __ATOMIC_ACQUIRE)) {
#if TUNIX_LOG_MIRROR
            // Allow other threads to run between batches under an IRQ storm.
            thread::sleep_until(clock::now() + 1000000);
#endif
            continue;
        }
#if TUNIX_LOG_TEST
        // Bounded isolated-fixture pulses qualify the real poll/wait path.
        if (ticks < 640 && ++ticks % 10 == 0)
            KLOG(info, "log-test", "follow notification probe=%u", uint64_t(ticks / 10));
#endif
        bool pending = false;
        for (unsigned i = 0; i < ring_count; ++i) {
            const auto now = ring(i).end();
            if (now.sequence != last[i].sequence || now.dropped != last[i].dropped)
                pending = true;
            last[i] = now;
        }
        if (pending)
            notify();
        thread::sleep_until(clock::now() + 10000000);
    }
}

unsigned available(vfs::File& file) {
    if (file.closing())
        return TU_POLLHUP;
    auto& reader = *static_cast<Reader*>(file.context);
    LockedIrq guard(reader.lock);
    for (unsigned i = 0; i < ring_count; ++i)
        if (ring(i).ready(reader.cursor[i], reader.limit[i]))
            return TU_POLLIN;
    return reader.follow ? 0 : TU_POLLIN; // A snapshot's EOF is readable.
}

unsigned readiness(vfs::File& file) {
    return privileged() ? available(file) : unsigned(TU_POLLERR);
}

long read(vfs::File& file, vfs::Transfer& transfer, size_t bytes) {
    if (!privileged())
        return -TU_EPERM;
    if (bytes < sizeof(tunix_log_record))
        return -TU_EMSGSIZE;
    int64_t position;
    if (!vfs::position_begin(file, position))
        return -TU_EINTR;

    struct Finish {
        vfs::File& file;

        ~Finish() {
            vfs::position_end(file, 0);
        }
    } finish{file};

    auto& reader = *static_cast<Reader*>(file.context);
    for (;;) {
        if (!privileged())
            return -TU_EPERM;
        bool busy = false;
        for (unsigned checked = 0; checked < ring_count; ++checked) {
            unsigned index;
            Cursor cursor, next;
            End limit;
            {
                LockedIrq guard(reader.lock);
                index = (reader.next + checked) % ring_count;
                cursor = reader.cursor[index];
                limit = reader.limit[index];
            }
            tunix_log_record record{};
            Read result;
            {
                x86::IrqGuard guard;
                result = ring(index).read(cursor, limit, record, next);
            }
            if (result == Read::busy) {
                busy = true;
                continue;
            }
            if (result != Read::record)
                continue;
            record.ring = index;
            record.reserved = 0;
            if (record.flags & TU_LOG_LOSS) {
                record.cpu = index ? index - 1 : UINT32_MAX;
                record.level = 1;
                if (!index)
                    record.flags |= TU_LOG_EARLY;
            }
            // Only the logical consumption reservation survives this copy.
            // Faulting userspace cannot block ring writers or consume a record.
            if (!transfer.out(transfer.context, 0, &record, sizeof(record)))
                return -TU_EFAULT;
            {
                LockedIrq guard(reader.lock);
                reader.cursor[index] = next;
                reader.next = (index + 1) % ring_count;
            }
            return sizeof(record);
        }
        if (file.closing())
            return 0;
        if (!reader.follow && !busy)
            return 0;
        if (__atomic_load_n(&file.flags, __ATOMIC_ACQUIRE) & TU_O_NONBLOCK)
            return -TU_EAGAIN;
        const auto result = changed.wait(
            [](void* context) { return available(*static_cast<vfs::File*>(context)) != 0; }, &file,
            UINT64_MAX, true);
        if (result != thread::WaitResult::ready)
            return -TU_EINTR;
    }
}

void release(vfs::File& file) {
    auto* reader = static_cast<Reader*>(file.context);
    if (reader->follow)
        __atomic_sub_fetch(&followers, 1u, __ATOMIC_ACQ_REL);
    reader->~Reader();
    memory::deallocate(reader);
}

void stat(vfs::File&, tunix_stat& out) {
    out = {};
    out.st_mode = TU_S_IFCHR | 0400;
    out.st_nlink = 1;
}

const vfs::Operations operations{read,      nullptr,
                                 nullptr,   release,
                                 readiness, [](vfs::File&) { return &events; },
                                 stat,      false,
                                 false,     [](vfs::File&) { notify(); },
                                 true};

long install(vfs::File& file, user::Files* files, uint64_t rights) {
    const vfs::Descriptor descriptor{&file, rights, true};
    int slot = -1;
    const auto installed = vfs::install_received(
        *files, &descriptor, 1, true,
        [](void* context, const int* slots, unsigned count) {
            if (count != 1)
                return false;
            *static_cast<int*>(context) = slots[0];
            return true;
        },
        &slot);
    vfs::put(&file);
    return installed < 0 ? installed : slot;
}

#if TUNIX_HARDWARE_SURVEY
long boot_read(vfs::File& file, vfs::Transfer& transfer, size_t bytes) {
    if (user::active_service_role(*user::current_task()->process) != service_image::Role::init)
        return -TU_EPERM;
    int64_t position;
    if (!vfs::position_begin(file, position))
        return -TU_EINTR;
    const auto& window = *static_cast<diagnostic::BootLog::Window*>(file.context);
    char output[diagnostic::BootLog::max_read];
    size_t copied = 0;
    long result = 0;
    const auto offset = window.begin + position;
    if (offset < window.end) {
        if (bytes > window.end - offset)
            bytes = window.end - offset;
        const auto status = diagnostic::transcript.read(offset, output, bytes, copied);
        if (status != diagnostic::BootLog::Result::ok)
            result = status == diagnostic::BootLog::Result::busy ? -TU_EAGAIN : -TU_EIO;
        else if (copied && !transfer.out(transfer.context, 0, output, copied))
            result = -TU_EFAULT;
        else
            result = copied;
    }
    vfs::position_end(file, position + (result > 0 ? result : 0));
    return result;
}

const vfs::Operations boot_operations{
    boot_read, nullptr, nullptr, [](vfs::File& file) { memory::deallocate(file.context); },
    nullptr,   nullptr, stat};

long open_boot(user::Process& process) {
    if (user::active_service_role(process) != service_image::Role::init)
        return -TU_EPERM;
    auto* file = memory::allocate(sizeof(vfs::File), alignof(vfs::File));
    auto* context =
        memory::allocate(sizeof(diagnostic::BootLog::Window), alignof(diagnostic::BootLog::Window));
    if (!file || !context) {
        memory::deallocate(file);
        memory::deallocate(context);
        return -TU_ENOMEM;
    }
    auto* window = new (context) diagnostic::BootLog::Window;
    if (!diagnostic::transcript.window(*window)) {
        memory::deallocate(file);
        memory::deallocate(context);
        return -TU_EAGAIN;
    }
    auto& reader = *new (file) vfs::File{};
    reader.context = window;
    reader.operations = &boot_operations;
    reader.flags = TU_O_RDONLY;
    return install(reader, process.files, TU_RIGHT_READ | TU_RIGHT_STAT);
}
#endif

}

void capture(unsigned level, const char* component, const char* text, va_list args,
             bool defer_console_output) {
    x86::IrqGuard guard;
    const auto cpu = x86::current_cpu().id.value;
    const bool runtime = __atomic_load_n(&initialized, __ATOMIC_ACQUIRE);
    const unsigned index = runtime ? cpu + 1 : 0;
    tunix_log_record record{};
    record.version = TU_LOG_VERSION;
    record.bytes = sizeof(record);
    record.ring = index;
    record.cpu = cpu;
    record.level = level;
    if (!index)
        record.flags |= TU_LOG_EARLY;
    if (runtime && clock::common_tsc()) {
        record.timestamp_ns = clock::now();
        record.flags |= TU_LOG_TIMESTAMP;
    }
    if (!component)
        component = "(null)";
    while (*component && record.component_bytes < sizeof(record.component))
        record.component[record.component_bytes++] = *component++;
    if (*component)
        record.flags |= TU_LOG_TRUNCATED;
    if (!kernel::format::write(text, args, [&](char value) {
            if (record.text_bytes == sizeof(record.text))
                return false;
            record.text[record.text_bytes++] = value;
            return true;
        }))
        record.flags |= TU_LOG_TRUNCATED;
    if (defer_console_output && record.text_bytes && record.text[record.text_bytes - 1] == '\n')
        --record.text_bytes;
#if TUNIX_LOG_MIRROR
    if (defer_console_output)
        record.reserved = deferred_console;
    if (ring(index).append(record, defer_console_output) && defer_console_output &&
        !__atomic_exchange_n(&console_pending, true, __ATOMIC_ACQ_REL))
        observers.wake_one();
#else
    ring(index).append(record);
#endif
}

bool initialize() {
    const auto cpus = smp::online_count();
    if (!cpu_rings.allocate(cpus) || !worker_ends.allocate(size_t(cpus) + 1))
        return false;
#if TUNIX_LOG_MIRROR
    if (!console_cursors.allocate(size_t(cpus) + 1))
        return false;
#endif

    memory::ByteView setting;
    uint64_t requested = 0;
    if (!memory::boot_information().argument("log_buf_len", setting) ||
        (setting.data && !parse_buffer_size(setting.data, setting.size, requested))) {
        KLOG(warning, "log", "ignoring malformed log_buf_len");
    }
    const size_t requested_per_cpu = requested / cpus / sizeof(tunix_log_record);
    size_t records = requested_per_cpu > default_records ? requested_per_cpu : default_records;
    if (!cpu_records.allocate(size_t(cpus) * records)) {
        if (records == default_records || !cpu_records.allocate(size_t(cpus) * default_records))
            return false;
        KLOG(warning, "log", "requested ring storage unavailable; using defaults");
        records = default_records;
    }
    for (unsigned cpu = 0; cpu < cpus; ++cpu)
        cpu_rings[cpu].bind(cpu_records.data + size_t(cpu) * records, records);
    ring_count = cpus + 1;
    if (!thread::create(worker, nullptr))
        return false;
    __atomic_store_n(&initialized, true, __ATOMIC_RELEASE);
    KLOG(info, "log", "runtime rings=%u records-per-cpu=%u storage-bytes=%u", uint64_t(cpus),
         uint64_t(records), uint64_t(cpu_records.size * sizeof(tunix_log_record)));
    return true;
}

long open(unsigned flags) {
#if TUNIX_HARDWARE_SURVEY
    const bool boot_trace = flags == TU_LOG_BOOT_TRACE;
#else
    constexpr bool boot_trace = false;
#endif
    if (!boot_trace && (flags & ~(TU_LOG_FOLLOW | TU_LOG_NONBLOCK)))
        return -TU_EINVAL;
    auto& process = *user::current_task()->process;
    if (!privileged() || user::capability_mode(process))
        return -TU_EPERM;
#if TUNIX_HARDWARE_SURVEY
    if (boot_trace)
        return open_boot(process);
#endif
    auto* storage = memory::allocate(sizeof(vfs::File), alignof(vfs::File));
    auto* context = memory::allocate(sizeof(Reader), alignof(Reader));
    if (!storage || !context) {
        memory::deallocate(storage);
        memory::deallocate(context);
        return -TU_ENOMEM;
    }
    auto* file = new (storage) vfs::File{};
    auto* reader = new (context) Reader;
    if (!reader->cursor.allocate(ring_count) || !reader->limit.allocate(ring_count)) {
        reader->~Reader();
        memory::deallocate(context);
        memory::deallocate(storage);
        return -TU_ENOMEM;
    }
    reader->follow = flags & TU_LOG_FOLLOW;
    if (reader->follow) {
        __atomic_add_fetch(&followers, 1u, __ATOMIC_RELEASE);
        observers.wake_one();
    } else
        for (unsigned i = 0; i < ring_count; ++i)
            reader->limit[i] = ring(i).end();
    file->context = reader;
    file->operations = &operations;
    file->flags = TU_O_RDONLY | ((flags & TU_LOG_NONBLOCK) ? TU_O_NONBLOCK : 0);
    return install(*file, process.files,
                   TU_RIGHT_READ | TU_RIGHT_POLL | TU_RIGHT_STAT | TU_RIGHT_SETFL);
}
}
