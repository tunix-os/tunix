#include <kernel/user_iovecs.hpp>
#include <kernel/vfs_nodes.hpp>
#include <kernel/ipc.hpp>
#include <kernel/cap_profile.hpp>
#include <kernel/heap.hpp>
#include <kernel/ram_copy.hpp>
#include "../proc/user_internal.hpp"
#include <new>

namespace kernel::ipc {
namespace {
constexpr unsigned capacity = 16384, maximum_message = 4096, maximum_records = 64;
// A pipe has one fixed-size byte buffer. Framed peers also retain descriptor
// records. Charge them separately so shell pipelines cannot consume the
// admission reserve for service communication, or vice versa.
constexpr unsigned objects_per_uid = 16, network_objects_per_uid = 96;
constexpr unsigned pipes_per_uid = 1024, maximum_uids = 64;

struct TransportBudget {
    SpinLock lock;
    unsigned maximum;
    unsigned objects = 0;
    struct Charge {
        uint32_t uid = 0;
        unsigned count = 0;
    } charges[maximum_uids]{};

    explicit constexpr TransportBudget(unsigned capacity) : maximum(capacity) {}

    bool charge(uint32_t uid, unsigned limit) {
        LockedIrq guard(lock);
        if (objects >= maximum)
            return false;
        Charge* free = nullptr;
        for (auto& entry : charges) {
            if (entry.count && entry.uid == uid) {
                if (entry.count >= limit)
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
        LockedIrq guard(lock);
        for (auto& entry : charges)
            if (entry.count && entry.uid == uid) {
                --entry.count;
                --objects;
                return;
            }
        debug::panic("ipc", "missing transport charge");
    }
};

TransportBudget pipes{4096}, peers{192};

struct Attachments {
    unsigned count = 0;
    vfs::Descriptor descriptors[vfs::max_transfer_descriptors]{};
};

struct StreamControl {
    StreamControl* next = nullptr;
    unsigned position = 0;
    Attachments attached;
};

void release_control(StreamControl* control) {
    while (control) {
        auto* next = control->next;
        for (unsigned i = 0; i < control->attached.count; ++i)
            vfs::drop_transfer(control->attached.descriptors[i]);
        memory::deallocate(control);
        local_socket_accounting.uncharge(sizeof(StreamControl));
        control = next;
    }
}

struct Payload {
    const uint8_t* start;
    const uint8_t* wrapped;
    unsigned first, remaining;

    bool copy(vfs::Transfer& transfer) const {
        return (!first || transfer.out(transfer.context, 0, start, first)) &&
               (!remaining || transfer.out(transfer.context, first, wrapped, remaining));
    }
};

using Delivery = long (*)(vfs::Transfer&, const Payload&, const Attachments&, bool);

struct Queue {
    SpinLock lock;
    thread::WaitQueue reader_available, readable, writable;
    bool reader_busy = false;
    unsigned head = 0, used = 0, records = 0;
    bool reader_closed = false, writer_closed = false;
    uint8_t bytes[capacity]{};
    unsigned record_head = 0;
    Attachments* attachments = nullptr; // Only framed transports hold descriptor records.
    StreamControl* control_head = nullptr;
    StreamControl** control_tail = &control_head;

    unsigned distance(unsigned position) const {
        return (position + capacity - head) % capacity;
    }

    void append_control(StreamControl*& control) {
        control->position = (head + used) % capacity;
        *control_tail = control;
        control_tail = &control->next;
        control = nullptr;
    }

    StreamControl* take_control(unsigned bytes) {
        auto* first = control_head;
        auto** end = &first;
        while (*end && distance((*end)->position) < bytes)
            end = &(*end)->next;
        control_head = *end;
        if (!control_head)
            control_tail = &control_head;
        *end = nullptr;
        return first;
    }

    Payload payload(unsigned start, unsigned count) const {
        const unsigned first = count < capacity - start ? count : capacity - start;
        return {bytes + start, bytes, first, count - first};
    }

    uint32_t packet_length() const {
        uint32_t length;
        auto* out = reinterpret_cast<uint8_t*>(&length);
        const auto record = payload(head, sizeof(length));
        x86::copy_ram(out, record.start, record.first);
        if (record.remaining)
            x86::copy_ram(out + record.first, record.wrapped, record.remaining);
        return length;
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
    tunix_ucred peer{};
    tunix_service_peer service_peer{};
    tunix_login_peer login_peer{};
    uint64_t profile_process = 0, profile_image = 0;
};

struct Transport {
    unsigned references = 2;
    uint32_t uid = 0, gid = 0, charged_uid = 0;
    TransportKind kind = TransportKind::channel;
    PollSource events;
    const TransportAccounting* accounting = nullptr;
    size_t allocation = 0;

    Endpoint endpoints[2];
};

struct Pipe : Transport {
    Queue queue;
};

struct Duplex : Transport {
    Queue queues[2];
};

struct Framed : Duplex {
    Attachments records[2][maximum_records]{};
};

struct NamedPipe : Transport {
    Queue queue;
    Endpoint ends[3]; // read, write and read/write descriptions
    thread::WaitQueue connected;
    unsigned readers = 0, writers = 0;
    uint64_t read_opens = 0, write_opens = 0;
};

bool byte_stream(const Transport& transport) {
    return transport.kind == TransportKind::pipe || transport.kind == TransportKind::stream;
}

bool socket(const Transport& transport) {
    return transport.kind == TransportKind::stream || transport.kind == TransportKind::packet ||
           transport.kind == TransportKind::datagram;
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

void discard_closed(Queue& queue) {
    for (;;) {
        Attachments discarded;
        StreamControl* control = nullptr;
        bool finished;
        {
            LockedIrq guard(queue.lock);
            if (!queue.reader_closed || queue.reader_busy)
                return;
            finished = !queue.records;
            if (finished) {
                if (queue.control_head)
                    control = queue.take_control(queue.used);
                queue.used = 0;
            } else {
                discarded = queue.attachments[queue.record_head];
                queue.attachments[queue.record_head] = {};
                queue.record_head = (queue.record_head + 1) % maximum_records;
                --queue.records;
            }
        }
        release_control(control);
        if (finished)
            return;
        for (unsigned i = 0; i < discarded.count; ++i)
            vfs::drop_transfer(discarded.descriptors[i]);
    }
}

void release_endpoint(Endpoint& endpoint) {
    auto& transport = *endpoint.transport;
    // Publish peer EOF before its write error. A poller can observe each queue
    // independently, including while discarded descriptor references retire.
    if (endpoint.output) {
        LockedIrq guard(endpoint.output->lock);
        endpoint.output->writer_closed = true;
    }
    if (endpoint.input) {
        {
            LockedIrq guard(endpoint.input->lock);
            endpoint.input->reader_closed = true;
        }
        discard_closed(*endpoint.input);
        changed(transport, *endpoint.input);
    }
    if (endpoint.output) {
        changed(transport, *endpoint.output);
    }
    if (!__atomic_sub_fetch(&transport.references, 1u, __ATOMIC_ACQ_REL)) {
        if (transport.accounting)
            transport.accounting->uncharge(transport.allocation);
        else
            (transport.kind == TransportKind::pipe ? pipes : peers).uncharge(transport.charged_uid);
        memory::deallocate(&transport);
    }
}

void release(vfs::File& file) {
    release_endpoint(*static_cast<Endpoint*>(file.context));
}

bool profile_owner(const Endpoint& endpoint) {
    if (!endpoint.profile_process)
        return true;
    auto* task = user::current_task();
    if (!task || !task->process)
        return false;
    auto& p = *task->process;
    auto* grant = p.space->cap_generation;
    return p.incarnation == endpoint.profile_process && p.image_epoch == endpoint.profile_image &&
           grant && grant->admits(user::credentials(p).user.effective);
}

long read_data(vfs::File& file, vfs::Transfer& transfer, size_t bytes, unsigned flags,
               Delivery delivery = nullptr) {
    auto& endpoint = *static_cast<Endpoint*>(file.context);
    if (!profile_owner(endpoint))
        return -TU_EPERM;
    auto& transport = *endpoint.transport;
    auto& queue = *endpoint.input; // Open access mode rejects the write endpoint.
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
        unsigned count = 0, consumed = 0, start = 0;
        Attachments attached;
        bool eof, short_buffer = false;
        {
            LockedIrq guard(queue.lock);
            eof = queue.reader_closed ||
                  (!queue.used && queue.writer_closed && transport.kind != TransportKind::datagram);
            if (queue.used && !queue.reader_closed) {
                start = queue.head;
                if (byte_stream(transport)) {
                    count = unsigned(bytes < queue.used ? bytes : queue.used);
                    // Atomicity bounds writes. The reader owns this queued
                    // prefix until checked copyout completes.
                    // The first attached byte delivers its control. End this
                    // recvmsg before the next control so both retain their
                    // position in the byte stream. Plain read drops control.
                    auto* control = queue.control_head;
                    if (delivery && control && queue.distance(control->position) < count) {
                        attached = control->attached;
                        if (control->next) {
                            const auto next = queue.distance(control->next->position);
                            if (next < count)
                                count = next;
                        }
                    }
                    consumed = count;
                } else {
                    const uint32_t length = queue.packet_length();
                    short_buffer = bytes < length && transport.kind == TransportKind::channel;
                    if (!short_buffer) {
                        count = unsigned(bytes < length ? bytes : length);
                        consumed = sizeof(length) + length;
                        attached = queue.attachments[queue.record_head];
                        start = (start + sizeof(length)) % capacity;
                    }
                }
            }
        }
        if (consumed) {
            // Reader serialization reserves the head across faultable copyout;
            // writers may append, but cannot overwrite unconsumed bytes.
            const auto payload = queue.payload(start, count);
            const bool truncated = !byte_stream(transport) && consumed - sizeof(uint32_t) > count;
            const long delivered = delivery ? delivery(transfer, payload, attached, truncated)
                                            : payload.copy(transfer) ? 0 : -TU_EFAULT;
            const bool copied = delivered >= 0;
            StreamControl* retired = nullptr;
            if (copied && !(flags & TU_MSG_PEEK)) {
                LockedIrq guard(queue.lock);
                if (queue.control_head)
                    retired = queue.take_control(consumed);
                queue.head = (queue.head + consumed) % capacity;
                queue.used -= consumed;
                if (!byte_stream(transport)) {
                    queue.attachments[queue.record_head] = {};
                    queue.record_head = (queue.record_head + 1) % maximum_records;
                    --queue.records;
                }
            }
            {
                LockedIrq guard(queue.lock);
                queue.reader_busy = false;
            }
            // An interrupted contender may abandon admission without claiming
            // the head; wake all so it cannot strand the next reader.
            queue.reader_available.wake_all();
            if (copied && !(flags & TU_MSG_PEEK)) {
                if (!byte_stream(transport))
                    for (unsigned i = 0; i < attached.count; ++i)
                        vfs::drop_transfer(attached.descriptors[i]);
                release_control(retired);
                // Consuming bytes makes room for writers. Reader admission was
                // released above; sleepers waiting for data need no wake here.
                queue.writable.wake_all();
                transport.events.notify();
            }
            discard_closed(queue);
            if (!copied)
                return delivered;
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
        discard_closed(queue);
        if (short_buffer)
            return -TU_EMSGSIZE;
        if (eof)
            return 0;
        if (nonblocking(file, flags))
            return -TU_EAGAIN;
        user::InterruptWait registration(queue.readable);
        const auto result = queue.readable.wait(
            [](void* pointer) {
                auto& endpoint = *static_cast<Endpoint*>(pointer);
                auto& queue = *endpoint.input;
                LockedIrq guard(queue.lock);
                return queue.used || queue.reader_closed ||
                       (queue.writer_closed && endpoint.transport->kind != TransportKind::datagram);
            },
            &endpoint, UINT64_MAX, true);
        if (result == thread::WaitResult::interrupted)
            return -TU_EINTR;
        if (result != thread::WaitResult::ready)
            return -TU_EINVAL;
    }
}

long write_data(vfs::File& file, vfs::Transfer& transfer, size_t bytes, unsigned flags,
                Attachments* attached = nullptr, StreamControl** control = nullptr) {
    auto& endpoint = *static_cast<Endpoint*>(file.context);
    if (!profile_owner(endpoint))
        return -TU_EPERM;
    auto& transport = *endpoint.transport;
    auto& queue = *endpoint.output;
    if (!byte_stream(transport) && bytes > maximum_message)
        return -TU_EMSGSIZE;
    if (!bytes && transport.kind != TransportKind::packet &&
        transport.kind != TransportKind::datagram)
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
            bool broken, write_closed;
            {
                LockedIrq guard(queue.lock);
                write_closed = queue.writer_closed;
                broken = queue.reader_closed || write_closed;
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
                        if (attached) {
                            queue.attachments[(queue.record_head + queue.records) %
                                              maximum_records] = *attached;
                            *attached = {}; // Queue takes the caller's owning references.
                        }
                        ++queue.records;
                        accepted = true;
                    }
                    if (sent) {
                        if (control && *control)
                            queue.append_control(*control);
                        queue.append(staging, sent);
                    }
                }
            }
            if (broken) {
                auto& task = *user::current_task();
                if (transport.kind != TransportKind::datagram && !(flags & TU_MSG_NOSIGNAL))
                    user::signal_send(task.process->pid, TU_SIGPIPE, task.tid);
                return done ? long(done)
                       : transport.kind == TransportKind::datagram && !write_closed
                           ? -TU_ECONNREFUSED
                           : -TU_EPIPE;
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
        queue.readable.wake_all();
        transport.events.notify();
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
        if (endpoint.input->writer_closed && endpoint.transport->kind != TransportKind::datagram &&
            (file.operations != &fifo_operations ||
             file.fifo_writer_epoch != static_cast<NamedPipe*>(endpoint.transport)->write_opens))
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

struct Message {
    user::Process* process;
    uintptr_t address;
    tunix_msghdr header;
    user::IoVectors vectors;
    unsigned flags;
    bool delivered = false;
};

bool message_copy(Message& message, size_t offset, void* data, size_t count, bool output) {
    auto* bytes = static_cast<uint8_t*>(data);
    for (unsigned i = 0; i < message.header.iovlen && count; ++i) {
        const auto& vector = message.vectors[i];
        if (offset >= vector.length) {
            offset -= vector.length;
            continue;
        }
        const auto part = count < vector.length - offset ? count : vector.length - offset;
        if (vector.base > UINTPTR_MAX - offset)
            return false;
        const auto address = vector.base + offset;
        if (output ? !user::copy_to(*message.process->space, address, bytes, part)
                   : !user::copy_from(*message.process->space, bytes, address, part))
            return false;
        count -= part;
        bytes += part;
        offset = 0;
    }
    return !count;
}

long deliver_message(vfs::Transfer& transfer, const Payload& payload, const Attachments& attached,
                     bool truncated) {
    auto& message = *static_cast<Message*>(transfer.context);
    unsigned room = 0;
    if (message.header.controllen >= sizeof(tunix_cmsghdr))
        room = unsigned((message.header.controllen - sizeof(tunix_cmsghdr)) / sizeof(int) >
                                vfs::max_transfer_descriptors
                            ? vfs::max_transfer_descriptors
                            : (message.header.controllen - sizeof(tunix_cmsghdr)) / sizeof(int));
    const unsigned wanted = attached.count < room ? attached.count : room;

    struct Output {
        Message* message;
        vfs::Transfer& transfer;
        const Payload& payload;
        unsigned offered;
        bool truncated;
    } output{&message, transfer, payload, attached.count, truncated};

    const auto result = vfs::install_received(
        *message.process->files, attached.descriptors, wanted, message.flags & TU_MSG_CMSG_CLOEXEC,
        [](void* pointer, const int* descriptors, unsigned count) {
            auto& output = *static_cast<Output*>(pointer);
            auto& message = *output.message;
            if (!output.payload.copy(output.transfer))
                return false;
            auto header = message.header;
            header.namelen = 0;
            header.flags = (output.truncated ? TU_MSG_TRUNC : 0) |
                           (count < output.offered ? TU_MSG_CTRUNC : 0);
            header.controllen = 0;
            if (count) {
                struct Control {
                    tunix_cmsghdr header;
                    int descriptors[vfs::max_transfer_descriptors];
                } control{};
                control.header = {sizeof(tunix_cmsghdr) + count * sizeof(int), TU_SOL_SOCKET, TU_SCM_RIGHTS};
                for (unsigned i = 0; i < count; ++i)
                    control.descriptors[i] = descriptors[i];
                const auto aligned = (control.header.length + 7) & ~uint64_t(7);
                header.controllen =
                    aligned < message.header.controllen ? aligned : control.header.length;
                if (!user::copy_to(*message.process->space, header.control, &control,
                                   header.controllen))
                    return false;
            }
            return user::copy_to(*message.process->space, message.address, &header, sizeof(header));
        },
        &output);
    if (result >= 0)
        message.delivered = true;
    return result;
}

const vfs::Operations operations{read, write, nullptr, release, ready, source, stat, true};
const vfs::Operations service_operations{read, write, nullptr, release, ready, source,
                                         stat, true,  false,   nullptr, true};

bool transport_file(const vfs::File& file) {
    return file.operations == &operations || file.operations == &service_operations;
}
}

namespace {
void close_fifo(vfs::File& file) {
    auto* end = static_cast<Endpoint*>(file.context);
    if (!end)
        return; // Rejected before joining the rendezvous.
    auto& state = *static_cast<NamedPipe*>(end->transport);
    auto& gate = *file.node->metadata_lock;
    if (!gate.lock())
        debug::panic("fifo", "invalid close context");
    {
        LockedIrq guard(state.queue.lock);
        if (end->input)
            state.queue.reader_closed = !--state.readers;
        if (end->output)
            state.queue.writer_closed = !--state.writers;
    }
    changed(state, state.queue);
    const bool last = !state.readers && !state.writers;
    if (last)
        file.node->fifo_state = nullptr;
    gate.unlock();
    if (last) {
        pipes.uncharge(state.charged_uid);
        memory::deallocate(&state);
    }
}

long open_fifo(vfs::File& file, unsigned flags, const security::Credentials& credentials) {
    auto& gate = *file.node->metadata_lock;
    const auto mode = flags & TU_O_ACCMODE;
    if (!gate.lock())
        return -TU_EINVAL;
    auto* state = static_cast<NamedPipe*>(file.node->fifo_state);
    if ((flags & TU_O_NONBLOCK) && mode == TU_O_WRONLY && (!state || !state->readers)) {
        gate.unlock();
        return -TU_ENXIO;
    }
    if (!state) {
        if (!pipes.charge(credentials.user.real, pipes_per_uid)) {
            gate.unlock();
            return -TU_ENFILE;
        }
        auto* storage = memory::allocate(sizeof(NamedPipe), alignof(NamedPipe));
        if (!storage) {
            pipes.uncharge(credentials.user.real);
            gate.unlock();
            return -TU_ENOMEM;
        }
        state = new (storage) NamedPipe{};
        state->charged_uid = credentials.user.real;
        state->kind = TransportKind::pipe;
        for (unsigned i = 0; i < 3; ++i)
            state->ends[i] = {state, i == TU_O_WRONLY ? nullptr : &state->queue,
                              i == TU_O_RDONLY ? nullptr : &state->queue};
        file.node->fifo_state = state;
    }
    auto& end = state->ends[mode];
    file.context = &end;

    struct Peer {
        NamedPipe& state;
        bool writer;
        uint64_t generation;
    };

    Peer peer{*state, mode == TU_O_RDONLY, 0};
    bool found;
    {
        LockedIrq guard(state->queue.lock);
        if (end.input) {
            ++state->readers;
            ++state->read_opens;
        }
        if (end.output) {
            ++state->writers;
            ++state->write_opens;
        }
        state->queue.reader_closed = !state->readers;
        state->queue.writer_closed = !state->writers;
        // An initial reader sees EOF but no POLLHUP until it has had a writer.
        file.fifo_writer_epoch = state->writers ? state->write_opens - 1 : state->write_opens;
        found = state->readers && state->writers;
        peer.generation = peer.writer ? state->write_opens : state->read_opens;
    }
    gate.unlock();
    state->connected.wake_all();
    changed(*state, state->queue);
    if (found || (flags & TU_O_NONBLOCK))
        return 0;
    // Remember a peer even if it completed its open and closed before we ran.
    user::InterruptWait registration(state->connected);
    auto result = state->connected.wait(
        [](void* arg) {
            auto& peer = *static_cast<Peer*>(arg);
            LockedIrq guard(peer.state.queue.lock);
            return (peer.writer ? peer.state.write_opens : peer.state.read_opens) !=
                   peer.generation;
        },
        &peer, UINT64_MAX, true);
    return result == thread::WaitResult::ready ? 0 : -TU_EINTR;
}
}

const vfs::Operations fifo_operations{.read = read,
                                      .write = write,
                                      .ioctl = nullptr,
                                      .release = close_fifo,
                                      .ready = ready,
                                      .source = source,
                                      .open_unlocked = open_fifo};

void bind_profile_transport(vfs::File& file, uint64_t process, uint64_t image) {
    auto& endpoint = *static_cast<Endpoint*>(file.context);
    endpoint.profile_process = process;
    endpoint.profile_image = image;
}

void bind_service_transport(vfs::File& file) {
    if (file.operations != &operations || file.slots) {
        debug::panic("ipc", "service transport already published");
    }
    file.operations = &service_operations;
}

long create_transport(unsigned flags, TransportKind kind, vfs::File* (&files)[2],
                      const TransportAccounting* accounting) {
    files[0] = files[1] = nullptr;
    if (flags & ~(TU_O_NONBLOCK | TU_O_CLOEXEC))
        return -TU_EINVAL;
    auto& process = *user::current_task()->process;
    const auto authority = user::credentials(process);
    const bool pipe = kind == TransportKind::pipe;
    auto& budget = pipe ? pipes : peers;
    const unsigned limit = pipe ? pipes_per_uid
                           : user::active_service_role(process) == service_image::Role::network
                               ? network_objects_per_uid : objects_per_uid;
    const bool framed = !pipe && kind != TransportKind::stream;
    const auto bytes = pipe ? sizeof(Pipe) : framed ? sizeof(Framed) : sizeof(Duplex);
    const auto allocation = bytes + 2 * sizeof(vfs::File);
    if (!(accounting ? accounting->charge(allocation) : budget.charge(authority.user.real, limit)))
        return -TU_ENFILE;
    auto* storage = memory::allocate(bytes, alignof(Framed));
    if (!storage) {
        if (accounting)
            accounting->uncharge(allocation);
        else
            budget.uncharge(authority.user.real);
        return -TU_ENOMEM;
    }
    Transport* common;
    Queue* forward;
    Queue* reverse = nullptr;
    if (pipe) {
        auto* single = new (storage) Pipe{};
        common = single;
        forward = &single->queue;
    } else {
        Duplex* duplex;
        if (framed) {
            auto* packet = new (storage) Framed{};
            for (unsigned i = 0; i < 2; ++i)
                packet->queues[i].attachments = packet->records[i];
            duplex = packet;
        } else {
            duplex = new (storage) Duplex{};
        }
        common = duplex;
        forward = &duplex->queues[0];
        reverse = &duplex->queues[1];
    }
    auto& transport = *common;
    transport.accounting = accounting;
    transport.allocation = allocation;
    transport.uid = authority.user.effective;
    transport.charged_uid = authority.user.real;
    transport.gid = authority.group.effective;
    transport.kind = kind;
    tunix_login_peer login{};
    if (!pipe)
        user::login_peer_snapshot(process, login);
    transport.endpoints[0] = {&transport, pipe ? forward : reverse, pipe ? nullptr : forward};
    transport.endpoints[1] = {&transport, pipe ? nullptr : forward, pipe ? forward : reverse};
    for (auto& endpoint : transport.endpoints) {
        endpoint.peer = {int32_t(process.pid), pipe ? authority.user.effective : login.uid,
                         pipe ? authority.group.effective : login.gid};
        endpoint.login_peer = login;
    }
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
    if (files[0] && files[1])
        return 0;
    // Dropping the second endpoint frees the transport.
    if (files[0])
        vfs::put(files[0]);
    else
        release_endpoint(transport.endpoints[0]);
    if (files[1])
        vfs::put(files[1]);
    else
        release_endpoint(transport.endpoints[1]);
    files[0] = files[1] = nullptr;
    return -TU_ENOMEM;
}

void set_peer(vfs::File& file, const tunix_ucred& peer) {
    static_cast<Endpoint*>(file.context)->peer = peer;
}

const tunix_ucred& transport_peer(const vfs::File& file) {
    return static_cast<const Endpoint*>(file.context)->peer;
}

void set_login_peer(vfs::File& file, const tunix_login_peer& peer) {
    static_cast<Endpoint*>(file.context)->login_peer = peer;
}

bool snapshot_service_peer(const vfs::File& file, tunix_login_peer& login, tunix_service_peer& service) {
    if (file.operations != &service_operations)
        return false;
    const auto& endpoint = *static_cast<const Endpoint*>(file.context);
    // Both records are immutable after endpoint publication. The owning File
    // pin supplies lifetime; no queue lock or process lookup is needed.
    login = endpoint.login_peer;
    service = endpoint.service_peer;
    return true;
}

void set_service_peer(vfs::File& file, const tunix_service_peer& peer) {
    static_cast<Endpoint*>(file.context)->service_peer = peer;
}

long create_pair(uintptr_t address, unsigned flags, TransportKind kind) {
    vfs::File* files[2];
    const auto error = create_transport(flags, kind, files);
    if (error)
        return error;

    struct Output {
        user::Space* space;
        uintptr_t address;
    } output{user::current_task()->process->space, address};

    vfs::Transfer transfer{&output,
                           [](void* pointer, size_t offset, const void* data, size_t count) {
                               auto& output = *static_cast<Output*>(pointer);
                               return offset <= UINTPTR_MAX - output.address &&
                                      user::copy_to(*output.space, output.address + offset, data,
                                                    count);
                           },
                           nullptr};
    const auto result = vfs::install_pair(*user::current_task()->process->files, *files[0],
                                          *files[1], flags & TU_O_CLOEXEC, transfer);
    vfs::put(files[0]);
    vfs::put(files[1]);
    return result;
}

long socket_pair(int domain, int type, int protocol, uintptr_t address) {
    if (domain != TU_AF_UNIX)
        return -TU_EAFNOSUPPORT;
    const unsigned flags = unsigned(type) & (TU_O_NONBLOCK | TU_O_CLOEXEC);
    const auto kind = unsigned(type) & ~(TU_O_NONBLOCK | TU_O_CLOEXEC);
    if ((kind != TU_SOCK_STREAM && kind != TU_SOCK_SEQPACKET && kind != TU_SOCK_DGRAM) || protocol)
        return -TU_EPROTONOSUPPORT;
    return create_pair(address, flags,
                       kind == TU_SOCK_STREAM  ? TransportKind::stream
                       : kind == TU_SOCK_DGRAM ? TransportKind::datagram
                                               : TransportKind::packet);
}

void shutdown_socket(vfs::File& file, int how, bool drain) {
    auto& endpoint = *static_cast<Endpoint*>(file.context);
    if (how != 0) {
        LockedIrq guard(endpoint.output->lock);
        endpoint.output->writer_closed = true;
    }
    if (how != 1) {
        {
            LockedIrq guard(endpoint.input->lock);
            endpoint.input->reader_closed = true;
        }
        if (drain)
            discard_closed(*endpoint.input);
        changed(*endpoint.transport, *endpoint.input);
    }
    if (how != 0)
        changed(*endpoint.transport, *endpoint.output);
}

long socket_shutdown(int descriptor, int how) {
    if (how < 0 || how > 2)
        return -TU_EINVAL;
    vfs::File* file;
    const auto error =
        vfs::get(*user::current_task()->process->files, descriptor, TU_RIGHT_SOCKET_CONTROL, file);
    if (error)
        return error;
    const bool valid = transport_file(*file) &&
                       socket(*static_cast<Endpoint*>(file->context)->transport);
    if (valid && !profile_owner(*static_cast<Endpoint*>(file->context))) {
        vfs::put(file);
        return -TU_EPERM;
    }
    if (valid)
        shutdown_socket(*file, how, true);
    vfs::put(file);
    return valid ? 0 : -TU_ENOTSOCK;
}

long service_peer(int descriptor, tunix_service_peer& result) {
    vfs::File* file;
    const auto error =
        vfs::get(*user::current_task()->process->files, descriptor, TU_RIGHT_SOCKET_CONTROL, file);
    if (error)
        return error;
    long status = -TU_ENOTSOCK;
    if (transport_file(*file)) {
        result = static_cast<Endpoint*>(file->context)->service_peer;
        status = 0;
    }
    vfs::put(file);
    return status;
}

long socket_option(int descriptor, int level, int option, uintptr_t value, uintptr_t length) {
    auto& process = *user::current_task()->process;
    vfs::File* file;
    const auto error = vfs::get(*process.files, descriptor, TU_RIGHT_SOCKET_CONTROL, file);
    if (error)
        return error;
    long result = -TU_ENOTSOCK;
    if (transport_file(*file)) {
        auto& endpoint = *static_cast<Endpoint*>(file->context);
        auto& transport = *endpoint.transport;
        if (socket(transport)) {
            result = -TU_ENOPROTOOPT;
            if (level == TU_SOL_SOCKET &&
                (option == TU_SO_PEERCRED || option == TU_SO_TYPE || option == TU_SO_ERROR ||
                 option == TUNIX_SO_SERVICE_PEER || option == TUNIX_SO_LOGIN_PEER)) {
                const int integer = option != TU_SO_TYPE                        ? 0
                                    : transport.kind == TransportKind::stream   ? TU_SOCK_STREAM
                                    : transport.kind == TransportKind::datagram ? TU_SOCK_DGRAM
                                                                                : TU_SOCK_SEQPACKET;
                const void* data = option == TU_SO_PEERCRED
                                       ? static_cast<const void*>(&endpoint.peer)
                                       : static_cast<const void*>(&integer);
                uint32_t size = option == TU_SO_PEERCRED ? sizeof(endpoint.peer) : sizeof(integer);
                if (option == TUNIX_SO_SERVICE_PEER) {
                    data = &endpoint.service_peer;
                    size = sizeof(endpoint.service_peer);
                }
                if (option == TUNIX_SO_LOGIN_PEER) {
                    data = &endpoint.login_peer;
                    size = sizeof(endpoint.login_peer);
                }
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

long transfer_socket(vfs::File& file, vfs::Transfer& transfer, size_t bytes,
                     unsigned flags, bool sending) {
    if (bytes > INT64_MAX)
        return -TU_EINVAL;
    return !bytes && byte_stream(*static_cast<Endpoint*>(file.context)->transport) ? 0
           : sending ? write_data(file, transfer, bytes, flags)
                     : read_data(file, transfer, bytes, flags);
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
    if (transport_file(*file) && socket(*static_cast<Endpoint*>(file->context)->transport)) {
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
        result = transfer_socket(*file, transfer, bytes, flags, sending);
    }
    vfs::put(file);
    return result;
}

long collect_socket_rights(user::Process& process, uintptr_t address, size_t bytes,
                           vfs::Descriptor* descriptors, unsigned& collected) {
    uint8_t control[128];
    if (bytes > sizeof(control))
        return -TU_EINVAL;
    if (bytes && !user::copy_from(*process.space, control, address, bytes))
        return -TU_EFAULT;
    for (size_t offset = 0; offset < bytes;) {
        tunix_cmsghdr item;
        if (bytes - offset < sizeof(item))
            return -TU_EINVAL;
        x86::copy_ram(&item, control + offset, sizeof(item));
        if (item.length < sizeof(item) || item.length > bytes - offset ||
            item.level != TU_SOL_SOCKET || item.type != TU_SCM_RIGHTS ||
            (item.length - sizeof(item)) % sizeof(int))
            return -TU_EINVAL;
        const size_t count = (item.length - sizeof(item)) / sizeof(int);
        if (count > vfs::max_transfer_descriptors - collected)
            return -TU_EMSGSIZE;
        for (unsigned i = 0; i < count; ++i) {
            int fd;
            x86::copy_ram(&fd, control + offset + sizeof(item) + i * sizeof(fd), sizeof(fd));
            if (auto error = vfs::get_transfer(*process.files, fd, descriptors[collected]))
                return error;
            ++collected;
        }
        const size_t advance = (item.length + 7) & ~size_t(7);
        if (advance >= bytes - offset)
            break;
        offset += advance;
    }
    return 0;
}

namespace {
long message_header(int descriptor, vfs::File* transport_file_override, uintptr_t address,
                    unsigned flags, bool sending, uint64_t outer_rights) {
    const unsigned supported =
        TU_MSG_DONTWAIT |
        (sending ? TU_MSG_NOSIGNAL : TU_MSG_PEEK | TU_MSG_TRUNC | TU_MSG_CMSG_CLOEXEC);
    if (flags & ~supported)
        return -TU_ENOTSUP;
    auto& process = *user::current_task()->process;
    Message message{&process, address, {}, {}, flags};
    if (!user::copy_from(*process.space, &message.header, address, sizeof(message.header)))
        return -TU_EFAULT;
    auto& header = message.header;
    // Connection-oriented wrappers report no source address through recvmsg.
    // Their local and remote bind addresses remain available through name queries.
    if ((header.name || header.namelen) && (!transport_file_override || sending))
        return -TU_ENOTSUP;
    if (header.iovlen > TU_IOV_MAX)
        return -TU_EMSGSIZE;
    if (auto error = message.vectors.snapshot(*process.space, header.iov, header.iovlen))
        return error;
    size_t total = 0;
    for (unsigned i = 0; i < header.iovlen; ++i) {
        if (message.vectors[i].length > INT64_MAX - total)
            return -TU_EINVAL;
        total += message.vectors[i].length;
    }
    vfs::File* file = transport_file_override;
    const uint64_t rights = (sending ? TU_RIGHT_WRITE : TU_RIGHT_READ) |
                            (header.controllen ? TU_RIGHT_TRANSFER : 0);
    if (file) {
        if (rights & ~outer_rights)
            return -TU_EPERM;
    } else if (auto error = vfs::get(*process.files, descriptor, rights, file)) {
        return error;
    }
    long result = -TU_ENOTSOCK;
    Attachments attached;
    StreamControl* control = nullptr;
    do {
        if (!transport_file(*file))
            break;
        auto& transport = *static_cast<Endpoint*>(file->context)->transport;
        if (!socket(transport))
            break;
        if (sending && header.controllen) {
            result = collect_socket_rights(process, header.control, header.controllen,
                                           attached.descriptors, attached.count);
            if (result)
                break;
            if (transport.kind == TransportKind::stream && total && attached.count) {
                result = -TU_ENOBUFS;
                if (!local_socket_accounting.charge(sizeof(StreamControl)))
                    break;
                auto* storage = memory::allocate(sizeof(StreamControl), alignof(StreamControl));
                if (!storage) {
                    local_socket_accounting.uncharge(sizeof(StreamControl));
                    break;
                }
                control = new (storage) StreamControl{nullptr, 0, attached};
                attached = {};
            }
        }
        vfs::Transfer transfer{&message,
                               [](void* p, size_t offset, const void* data, size_t count) {
                                   return message_copy(*static_cast<Message*>(p), offset,
                                                       const_cast<void*>(data), count, true);
                               },
                               [](void* p, size_t offset, void* data, size_t count) {
                                   return message_copy(*static_cast<Message*>(p), offset, data,
                                                       count, false);
                               }};
        if (sending)
            result = write_data(*file, transfer, total, flags, &attached, &control);
        else {
            result = !total && byte_stream(transport)
                         ? 0
                         : read_data(*file, transfer, total, flags, deliver_message);
            if (result == 0 && !message.delivered)
                result = deliver_message(transfer, {}, {}, false);
        }
    } while (false);
    release_control(control);
    for (unsigned i = 0; i < attached.count; ++i)
        vfs::drop_transfer(attached.descriptors[i]);
    if (!transport_file_override)
        vfs::put(file);
    return result;
}
}

long socket_message_header(int descriptor, uintptr_t address, unsigned flags, bool sending) {
    return message_header(descriptor, nullptr, address, flags, sending, 0);
}

long message_socket(vfs::File& file, uintptr_t address, unsigned flags, bool sending,
                    uint64_t outer_rights) {
    return message_header(-1, &file, address, flags, sending, outer_rights);
}
}
