#include <kernel/poll.hpp>
#include <kernel/heap.hpp>
#include <kernel/ram_copy.hpp>
#include "../proc/user_internal.hpp"
#include <new>

namespace kernel::ipc {
namespace {
constexpr unsigned capacity = 16384, maximum_message = 4096, maximum_records = 64;
constexpr unsigned maximum_objects = 64, objects_per_uid = 16;
SpinLock quota_lock;

struct Charge {
    uint32_t uid = 0;
    unsigned count = 0;
} charges[maximum_objects];

unsigned objects;

bool charge(uint32_t uid) {
    LockedIrq guard(quota_lock);
    if (objects == maximum_objects)
        return false;
    Charge* free = nullptr;
    for (auto& entry : charges) {
        if (entry.count && entry.uid == uid) {
            if (entry.count == objects_per_uid)
                return false;
            ++entry.count;
            ++objects;
            return true;
        }
        if (!entry.count && !free)
            free = &entry;
    }
    if (!free)
        return false;
    *free = {uid, 1};
    ++objects;
    return true;
}

void uncharge(uint32_t uid) {
    LockedIrq guard(quota_lock);
    for (auto& entry : charges)
        if (entry.count && entry.uid == uid) {
            --entry.count;
            --objects;
            return;
        }
    debug::panic("ipc", "missing transport charge");
}

struct Queue {
    SpinLock lock;
    thread::WaitQueue reader_available, readable, writable;
    bool reader_busy = false;
    unsigned head = 0, used = 0, records = 0;
    bool reader_closed = false, writer_closed = false;
    uint8_t bytes[capacity]{};

    void copy_out(unsigned offset, void* destination, unsigned count) {
        auto* out = static_cast<uint8_t*>(destination);
        const unsigned start = (head + offset) % capacity;
        const unsigned first = count < capacity - start ? count : capacity - start;
        x86::copy_ram(out, bytes + start, first);
        if (count != first)
            x86::copy_ram(out + first, bytes, count - first);
    }

    void append(const void* source, unsigned count) {
        const auto* in = static_cast<const uint8_t*>(source);
        const unsigned start = (head + used) % capacity;
        const unsigned first = count < capacity - start ? count : capacity - start;
        x86::copy_ram(bytes + start, in, first);
        if (count != first)
            x86::copy_ram(bytes, in + first, count - first);
        used += count;
    }
};
struct Transport;

struct Endpoint {
    Transport* transport;
    Queue* input;
    Queue* output;
};

struct Transport {
    unsigned references = 2;
    uint32_t uid = 0, gid = 0, charged_uid = 0;
    TransportKind kind = TransportKind::channel;
    tunix_ucred peer{};
    PollSource events;
    Queue queues[2];
    Endpoint endpoints[2];
};

bool byte_stream(const Transport& transport) {
    return transport.kind == TransportKind::pipe || transport.kind == TransportKind::stream;
}

bool socket(const Transport& transport) {
    return transport.kind == TransportKind::stream || transport.kind == TransportKind::packet;
}

bool nonblocking(vfs::File& file, unsigned flags = 0) {
    return (flags & TU_MSG_DONTWAIT) ||
           __atomic_load_n(&file.flags, __ATOMIC_ACQUIRE) & TU_O_NONBLOCK;
}

void changed(Transport& transport, Queue& queue) {
    queue.readable.wake_all();
    queue.writable.wake_all();
    transport.events.notify();
}

void release_endpoint(Endpoint& endpoint) {
    auto& transport = *endpoint.transport;
    if (endpoint.input) {
        {
            LockedIrq guard(endpoint.input->lock);
            endpoint.input->reader_closed = true;
        }
        changed(transport, *endpoint.input);
    }
    if (endpoint.output) {
        {
            LockedIrq guard(endpoint.output->lock);
            endpoint.output->writer_closed = true;
        }
        changed(transport, *endpoint.output);
    }
    if (!__atomic_sub_fetch(&transport.references, 1u, __ATOMIC_ACQ_REL)) {
        uncharge(transport.charged_uid);
        memory::deallocate(&transport);
    }
}

void release(vfs::File& file) {
    release_endpoint(*static_cast<Endpoint*>(file.context));
}

long read_data(vfs::File& file, vfs::Transfer& transfer, size_t bytes, unsigned flags) {
    auto& endpoint = *static_cast<Endpoint*>(file.context);
    auto& transport = *endpoint.transport;
    auto& queue = *endpoint.input; // Open access mode rejects the write endpoint.
    uint8_t staging[maximum_message];
    for (;;) {
        // Reserve the head across checked copyout without yield-polling a
        // contended file mutex. Signals and termination wake this exact queue.
        {
            user::InterruptWait registration(queue.reader_available);
            const auto claimed = queue.reader_available.wait(
                [](void* pointer) {
                    auto& queue = *static_cast<Queue*>(pointer);
                    LockedIrq guard(queue.lock);
                    if (queue.reader_busy)
                        return false;
                    queue.reader_busy = true;
                    return true;
                },
                &queue, nonblocking(file, flags) ? 0 : UINT64_MAX, true);
            if (claimed != thread::WaitResult::ready)
                return claimed == thread::WaitResult::interrupted ? -TU_EINTR : -TU_EAGAIN;
        }
        unsigned count = 0, consumed = 0;
        bool eof, short_buffer = false;
        {
            LockedIrq guard(queue.lock);
            eof = queue.reader_closed || (!queue.used && queue.writer_closed);
            if (queue.used && !queue.reader_closed) {
                if (byte_stream(transport)) {
                    count = unsigned(bytes < queue.used ? bytes : queue.used);
                    if (count > maximum_message)
                        count = maximum_message;
                    consumed = count;
                    queue.copy_out(0, staging, count);
                } else {
                    uint32_t length;
                    queue.copy_out(0, &length, sizeof(length));
                    short_buffer = bytes < length && transport.kind == TransportKind::channel;
                    if (!short_buffer) {
                        count = unsigned(bytes < length ? bytes : length);
                        consumed = sizeof(length) + length;
                        queue.copy_out(sizeof(length), staging, count);
                    }
                }
            }
        }
        if (consumed) {
            // Reader serialization reserves the head across faultable copyout;
            // writers may append, but cannot overwrite unconsumed bytes.
            const bool copied = !count || transfer.out(transfer.context, 0, staging, count);
            if (copied && !(flags & TU_MSG_PEEK)) {
                LockedIrq guard(queue.lock);
                queue.head = (queue.head + consumed) % capacity;
                queue.used -= consumed;
                if (!byte_stream(transport))
                    --queue.records;
            }
            {
                LockedIrq guard(queue.lock);
                queue.reader_busy = false;
            }
            // An interrupted contender may abandon admission without claiming
            // the head; wake all so it cannot strand the next reader.
            queue.reader_available.wake_all();
            if (copied && !(flags & TU_MSG_PEEK))
                changed(transport, queue);
            if (!copied)
                return -TU_EFAULT;
            return (flags & TU_MSG_TRUNC) && !byte_stream(transport)
                       ? long(consumed - sizeof(uint32_t))
                       : long(count);
        }
        {
            LockedIrq guard(queue.lock);
            queue.reader_busy = false;
        }
        // An interrupted contender may abandon admission without claiming
        // the head; wake all so it cannot strand the next reader.
        queue.reader_available.wake_all();
        if (short_buffer)
            return -TU_EMSGSIZE;
        if (eof)
            return 0;
        if (nonblocking(file, flags))
            return -TU_EAGAIN;
        user::InterruptWait registration(queue.readable);
        const auto result = queue.readable.wait(
            [](void* pointer) {
                auto& queue = *static_cast<Queue*>(pointer);
                LockedIrq guard(queue.lock);
                return queue.used || queue.writer_closed || queue.reader_closed;
            },
            &queue, UINT64_MAX, true);
        if (result == thread::WaitResult::interrupted)
            return -TU_EINTR;
        if (result != thread::WaitResult::ready)
            return -TU_EINVAL;
    }
}

long write_data(vfs::File& file, vfs::Transfer& transfer, size_t bytes, unsigned flags) {
    auto& endpoint = *static_cast<Endpoint*>(file.context);
    auto& transport = *endpoint.transport;
    auto& queue = *endpoint.output;
    if (!byte_stream(transport) && bytes > maximum_message)
        return -TU_EMSGSIZE;
    if (!bytes && transport.kind != TransportKind::packet)
        return 0;
    uint8_t staging[maximum_message];
    size_t done = 0;
    bool first = true;
    while (first || done < bytes) {
        first = false;
        const unsigned count =
            unsigned(bytes - done < maximum_message ? bytes - done : maximum_message);
        if (count && !transfer.in(transfer.context, done, staging, count))
            return done ? long(done) : -TU_EFAULT;
        unsigned sent = 0;
        bool accepted = false;
        for (;;) {
            bool broken;
            {
                LockedIrq guard(queue.lock);
                broken = queue.reader_closed || queue.writer_closed;
                if (!broken) {
                    const unsigned room = capacity - queue.used;
                    if (byte_stream(transport)) {
                        // Small writes are indivisible; large writes may use any
                        // available space and interleave at chunk boundaries.
                        if (room >= count || (bytes > maximum_message && room))
                            sent = room < count ? room : count;
                    } else if (queue.records < maximum_records &&
                               room >= count + sizeof(uint32_t)) {
                        sent = count;
                        queue.append(&count, sizeof(uint32_t));
                        ++queue.records;
                        accepted = true;
                    }
                    if (sent)
                        queue.append(staging, sent);
                }
            }
            if (broken) {
                auto& task = *user::current_task();
                if (!(flags & TU_MSG_NOSIGNAL))
                    user::signal_send(task.process->pid, TU_SIGPIPE, task.tid);
                return done ? long(done) : -TU_EPIPE;
            }
            if (sent || accepted)
                break;
            if (nonblocking(file, flags))
                return done ? long(done) : -TU_EAGAIN;

            struct Query {
                Queue* queue;
                unsigned needed;
                bool pipe;
            } query{&queue,
                    byte_stream(transport) && bytes > maximum_message
                        ? 1u
                        : count + (byte_stream(transport) ? 0u : unsigned(sizeof(uint32_t))),
                    byte_stream(transport)};

            user::InterruptWait registration(queue.writable);
            const auto result = queue.writable.wait(
                [](void* pointer) {
                    auto& query = *static_cast<Query*>(pointer);
                    LockedIrq guard(query.queue->lock);
                    return query.queue->reader_closed || query.queue->writer_closed ||
                           (capacity - query.queue->used >= query.needed &&
                            (query.pipe || query.queue->records < maximum_records));
                },
                &query, UINT64_MAX, true);
            if (result == thread::WaitResult::interrupted)
                return done ? long(done) : -TU_EINTR;
            if (result != thread::WaitResult::ready)
                return done ? long(done) : -TU_EINVAL;
        }
        done += sent;
        changed(transport, queue);
        if (thread::interruption_pending())
            return long(done);
    }
    return long(done);
}

unsigned ready(vfs::File& file) {
    auto& endpoint = *static_cast<Endpoint*>(file.context);
    unsigned result = 0;
    if (endpoint.input) {
        LockedIrq guard(endpoint.input->lock);
        if (endpoint.input->used || endpoint.input->reader_closed)
            result |= TU_POLLIN;
        if (endpoint.input->writer_closed)
            result |= TU_POLLHUP;
    }
    if (endpoint.output) {
        LockedIrq guard(endpoint.output->lock);
        const auto needed =
            byte_stream(*endpoint.transport) ? maximum_message : unsigned(sizeof(uint32_t)) + 1;
        if (endpoint.output->reader_closed || endpoint.output->writer_closed)
            result |= TU_POLLERR;
        else if (capacity - endpoint.output->used >= needed &&
                 (byte_stream(*endpoint.transport) || endpoint.output->records < maximum_records))
            result |= TU_POLLOUT;
    }
    return result;
}

PollSource* source(vfs::File& file) {
    return &static_cast<Endpoint*>(file.context)->transport->events;
}

void stat(vfs::File& file, tunix_stat& out) {
    auto& transport = *static_cast<Endpoint*>(file.context)->transport;
    out.st_mode = (transport.kind == TransportKind::pipe ? 0010000u : 0140000u) | 0600;
    out.st_uid = transport.uid;
    out.st_gid = transport.gid;
    out.st_nlink = 1;
    out.st_blksize = maximum_message;
}

long read(vfs::File& file, vfs::Transfer& transfer, size_t bytes) {
    return read_data(file, transfer, bytes, 0);
}

long write(vfs::File& file, vfs::Transfer& transfer, size_t bytes) {
    return write_data(file, transfer, bytes, 0);
}

const vfs::Operations operations{read, write, nullptr, release, ready, source, stat, true};
}

long create_pair(uintptr_t address, unsigned flags, TransportKind kind) {
    if (flags & ~(TU_O_NONBLOCK | TU_O_CLOEXEC))
        return -TU_EINVAL;
    auto& process = *user::current_task()->process;
    const auto authority = user::credentials(process);
    if (!charge(authority.user.real))
        return -TU_ENFILE;
    auto* storage = memory::allocate(sizeof(Transport), alignof(Transport));
    if (!storage) {
        uncharge(authority.user.real);
        return -TU_ENOMEM;
    }
    auto& transport = *new (storage) Transport{};
    transport.uid = authority.user.effective;
    transport.charged_uid = authority.user.real;
    transport.gid = authority.group.effective;
    transport.kind = kind;
    transport.peer = {int32_t(process.pid), authority.user.effective, authority.group.effective};
    const bool pipe = kind == TransportKind::pipe;
    transport.endpoints[0] = {&transport, pipe ? &transport.queues[0] : &transport.queues[1],
                              pipe ? nullptr : &transport.queues[0]};
    transport.endpoints[1] = {&transport, pipe ? nullptr : &transport.queues[0],
                              pipe ? &transport.queues[0] : &transport.queues[1]};
    vfs::File* files[2]{};
    for (unsigned i = 0; i < 2; ++i) {
        auto* buffer = memory::allocate(sizeof(vfs::File), alignof(vfs::File));
        if (!buffer)
            break;
        files[i] = new (buffer) vfs::File{};
        files[i]->operations = &operations;
        files[i]->context = &transport.endpoints[i];
        files[i]->flags =
            (flags & TU_O_NONBLOCK) | (pipe ? (i ? TU_O_WRONLY : TU_O_RDONLY) : TU_O_RDWR);
    }
    long result = -TU_ENOMEM;
    if (files[0] && files[1]) {
        struct Output {
            user::Space* space;
            uintptr_t address;
        } output{process.space, address};

        vfs::Transfer transfer{&output,
                               [](void* pointer, size_t offset, const void* data, size_t count) {
                                   auto& output = *static_cast<Output*>(pointer);
                                   return offset <= UINTPTR_MAX - output.address &&
                                          user::copy_to(*output.space, output.address + offset,
                                                        data, count);
                               },
                               nullptr};
        result =
            vfs::install_pair(*process.files, *files[0], *files[1], flags & TU_O_CLOEXEC, transfer);
    }
    // Last put frees the transport, so never read its endpoints afterward.
    if (files[0])
        vfs::put(files[0]);
    else
        release_endpoint(transport.endpoints[0]);
    if (files[1])
        vfs::put(files[1]);
    else
        release_endpoint(transport.endpoints[1]);
    return result;
}

long socket_pair(int domain, int type, int protocol, uintptr_t address) {
    if (domain != TU_AF_UNIX)
        return -TU_EAFNOSUPPORT;
    const unsigned flags = unsigned(type) & (TU_O_NONBLOCK | TU_O_CLOEXEC);
    const auto kind = unsigned(type) & ~(TU_O_NONBLOCK | TU_O_CLOEXEC);
    if ((kind != TU_SOCK_STREAM && kind != TU_SOCK_SEQPACKET) || protocol)
        return -TU_EPROTONOSUPPORT;
    return create_pair(address, flags,
                       kind == TU_SOCK_STREAM ? TransportKind::stream : TransportKind::packet);
}

long socket_shutdown(int descriptor, int how) {
    if (how < 0 || how > 2)
        return -TU_EINVAL;
    vfs::File* file;
    const auto error =
        vfs::get(*user::current_task()->process->files, descriptor, TU_RIGHT_SOCKET_CONTROL, file);
    if (error)
        return error;
    long result = -TU_ENOTSOCK;
    if (file->operations == &operations) {
        auto& endpoint = *static_cast<Endpoint*>(file->context);
        if (socket(*endpoint.transport)) {
            if (how != 1) {
                {
                    LockedIrq guard(endpoint.input->lock);
                    endpoint.input->reader_closed = true;
                }
                changed(*endpoint.transport, *endpoint.input);
            }
            if (how != 0) {
                {
                    LockedIrq guard(endpoint.output->lock);
                    endpoint.output->writer_closed = true;
                }
                changed(*endpoint.transport, *endpoint.output);
            }
            result = 0;
        }
    }
    vfs::put(file);
    return result;
}

long socket_option(int descriptor, int level, int option, uintptr_t value, uintptr_t length) {
    auto& process = *user::current_task()->process;
    vfs::File* file;
    const auto error = vfs::get(*process.files, descriptor, TU_RIGHT_SOCKET_CONTROL, file);
    if (error)
        return error;
    long result = -TU_ENOTSOCK;
    if (file->operations == &operations) {
        auto& transport = *static_cast<Endpoint*>(file->context)->transport;
        if (socket(transport)) {
            result = -TU_ENOPROTOOPT;
            if (level == TU_SOL_SOCKET &&
                (option == TU_SO_PEERCRED || option == TU_SO_TYPE || option == TU_SO_ERROR)) {
                const int integer = option != TU_SO_TYPE                      ? 0
                                    : transport.kind == TransportKind::stream ? TU_SOCK_STREAM
                                                                              : TU_SOCK_SEQPACKET;
                const void* data = option == TU_SO_PEERCRED
                                       ? static_cast<const void*>(&transport.peer)
                                       : static_cast<const void*>(&integer);
                uint32_t size = option == TU_SO_PEERCRED ? sizeof(transport.peer) : sizeof(integer);
                uint32_t supplied;
                result = -TU_EFAULT;
                if (user::copy_from(*process.space, &supplied, length, sizeof(supplied))) {
                    if (supplied < size)
                        size = supplied;
                    if ((!size || user::copy_to(*process.space, value, data, size)) &&
                        user::copy_to(*process.space, length, &size, sizeof(size)))
                        result = 0;
                }
            }
        }
    }
    vfs::put(file);
    return result;
}

long socket_message(int descriptor, uintptr_t address, size_t bytes, unsigned flags, bool sending) {
    const unsigned supported =
        TU_MSG_DONTWAIT | (sending ? TU_MSG_NOSIGNAL : TU_MSG_PEEK | TU_MSG_TRUNC);
    if (flags & ~supported)
        return -TU_ENOTSUP;
    if (bytes > INT64_MAX)
        return -TU_EINVAL;
    auto& process = *user::current_task()->process;
    vfs::File* file;
    const auto error =
        vfs::get(*process.files, descriptor, sending ? TU_RIGHT_WRITE : TU_RIGHT_READ, file);
    if (error)
        return error;
    long result = -TU_ENOTSOCK;
    if (file->operations == &operations &&
        socket(*static_cast<Endpoint*>(file->context)->transport)) {
        struct Buffer {
            user::Space* space;
            uintptr_t address;
        } buffer{process.space, address};

        vfs::Transfer transfer{
            &buffer,
            [](void* p, size_t offset, const void* data, size_t count) {
                auto& buffer = *static_cast<Buffer*>(p);
                return offset <= UINTPTR_MAX - buffer.address &&
                       user::copy_to(*buffer.space, buffer.address + offset, data, count);
            },
            [](void* p, size_t offset, void* data, size_t count) {
                auto& buffer = *static_cast<Buffer*>(p);
                return offset <= UINTPTR_MAX - buffer.address &&
                       user::copy_from(*buffer.space, data, buffer.address + offset, count);
            }};
        result = !bytes && byte_stream(*static_cast<Endpoint*>(file->context)->transport) ? 0
                 : sending ? write_data(*file, transfer, bytes, flags)
                           : read_data(*file, transfer, bytes, flags);
    }
    vfs::put(file);
    return result;
}
}
