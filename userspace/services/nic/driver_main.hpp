// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "../build_version.hpp"
#include "../benchmark_wait.hpp"
#include "protocol.hpp"
#include "hardware_queue.hpp"
#include "shared.hpp"
#include "../shared_event.hpp"
#include "../control_runtime.hpp"
#include <tunix.h>
#include <tunix/capability.h>
#include <tunix/device.h>
#include <tunix/internal/account_ids.hpp>
#include <tunix/ipc.h>
#include <tunix/service.h>
#include <tunix/network_service.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <pthread.h>
#include <sched.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#if TUNIX_NETWORK_BENCHMARK
#include "../benchmark_cpu.hpp"
#endif

namespace {
using namespace raw_nic;
using tunix::service::EventState;
using tunix::service::SharedEvent;

void check(bool okay, const char* text) {
    if (!okay) {
        dprintf(2, "nic: FAILED %s errno=%d\n", text, errno);
        _exit(1); // The kernel retains and retires the complete hardware grant.
    }
}

tunix_device_request request(unsigned operation) {
    tunix_device_request r{};
    r.version = TUNIX_DEVICE_VERSION;
    r.size = sizeof(r);
    r.operation = operation;
    return r;
}

uint64_t now() {
    timespec value{};
    clock_gettime(CLOCK_MONOTONIC, &value);
    return uint64_t(value.tv_sec) * 1000000000 + value.tv_nsec;
}

bool call(int fd, tunix_device_request& r) {
    return ioctl(fd, TUNIX_DEVICE_IOCTL, &r) == 0;
}

struct Driver;

/** One persistent worker owns one hardware pair, its shared transport and client.
 * The dispatcher only publishes a fresh connection into an empty slot and
 * broadcasts advisory IRQ events. Join before touching worker-owned transport
 * backing; CPU joining alone never proves hardware DMA retirement. */
struct Worker {
    Driver& driver;
    unsigned index;
    HardwareQueue hardware;
    Transport shared;
    pthread_t thread{};
    int client = -1; // Atomic dispatcher-to-worker ownership transfer.
    Header first{};
    bool delegated{}, ready{};
    uint64_t raw_tx{}, raw_rx{}, waits{};
    bool irq_pending{};
    // Advisory samples only: the dispatcher never reads mutable queue state.
    uint64_t sampled_tx{}, sampled_rx{}, sampled_dropped{}, sampled_waits{};

    void sample() {
        __atomic_store_n(&sampled_tx, raw_tx + shared.tx, __ATOMIC_RELAXED);
        __atomic_store_n(&sampled_rx, raw_rx + shared.rx, __ATOMIC_RELAXED);
        __atomic_store_n(&sampled_dropped, shared.dropped + hardware.wire_drops(),
                         __ATOMIC_RELAXED);
        __atomic_store_n(&sampled_waits, waits, __ATOMIC_RELAXED);
    }

    Worker(Driver& d, unsigned i, uint64_t instance) : driver(d), index(i), shared(instance) {}

    bool stopped() const;
    SharedEvent event();
    bool wait(uint64_t observed, pollfd* input, uint64_t deadline, bool shared_wait = false);
    bool transmit(const uint8_t* bytes, unsigned size);
    unsigned receive(uint8_t* bytes);
    bool connection(int fd);
    void run();
};

struct Driver {
    uint64_t instance{}, mac{}, interrupts{};
    unsigned pairs{};
    static constexpr uint64_t policy = driver_policy;
    volatile uint8_t* realtek_registers = nullptr;
    uint8_t* realtek_arena = nullptr;

    int counters(uint8_t* out) const {
        using namespace tunix::rtl8169;
        if (!realtek_registers)
            return ENOTSUP;
        auto* reg = reinterpret_cast<volatile uint32_t*>(realtek_registers);
        if (reg[0x10 / 4] & 9)
            return EBUSY;
        const auto command = realtek_registers[0x37];
        if (command == 0xff || !(command & 8))
            return EIO;
        // RTL8168H CounterDump DMA. A timed-out command retains its dedicated
        // destination for the entire grant, and a busy dump is never replaced.
        reg[0x14 / 4] = 0;
        (void)realtek_registers[0x37];
        reg[0x10 / 4] = iova + tally;
        reg[0x10 / 4] = (iova + tally) | 8;
        const auto deadline = now() + 10000000;
        while (reg[0x10 / 4] & 8) {
            if (now() >= deadline)
                return ETIMEDOUT;
            sched_yield();
        }
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        memcpy(out, realtek_arena + tally + 8, 8);
        memcpy(out + 8, realtek_arena + tally, 8);
        memcpy(out + 16, realtek_arena + tally + 24, 8);
        return 0;
    }

    uint32_t reported_link = UINT32_MAX;
    uint64_t next_link_sample = 0;

    uint32_t link() const {
        if (!realtek_registers)
            return 0; // Other backends do not promise carrier sampling yet.
        const auto status = realtek_registers[0x6c];
        if (status == 0xff)
            return 0;
        const unsigned speed = status & 16 ? 1000 : status & 8 ? 100 : status & 4 ? 10 : 0;
        return status & 2 ? (3 | (status & 1 ? 4 : 0) | (speed << 16)) : 1;
    }

    void report_link() {
        if (!realtek_registers || now() < next_link_sample)
            return;
        next_link_sample = now() + 1000000000;
        const auto state = link();
        if (state != reported_link) {
            const bool up = (state & 3) == 3;
            const auto phy = up ? realtek_registers[0x6c] : 0;
            dprintf(2, "rtl8169: carrier=%s speed=%u duplex=%s pause-rx=%u pause-tx=%u\n",
                    !(state & 1) ? "unknown"
                    : up         ? "up"
                                 : "down",
                    state >> 16,
                    !up         ? "unknown"
                    : state & 4 ? "full"
                                : "half",
                    unsigned(bool(phy & 0x20)), unsigned(bool(phy & 0x40)));
            reported_link = state;
        }
    }

    void statistics(uint8_t* out) const {
        put(out, policy, 4);
        put(out + 4, link(), 4);
        uint64_t tx = 0, rx = 0, dropped = 0, waits = 0;
        for (unsigned i = 0; i < pairs; ++i) {
            tx += __atomic_load_n(&workers[i]->sampled_tx, __ATOMIC_RELAXED);
            rx += __atomic_load_n(&workers[i]->sampled_rx, __ATOMIC_RELAXED);
            dropped += __atomic_load_n(&workers[i]->sampled_dropped, __ATOMIC_RELAXED);
            waits += __atomic_load_n(&workers[i]->sampled_waits, __ATOMIC_RELAXED);
        }
        put(out + 8, tx, 8);
        put(out + 16, rx, 8);
        put(out + 24, dropped, 8);
        put(out + 32, __atomic_load_n(&interrupts, __ATOMIC_RELAXED), 8);
        put(out + 40, waits, 8);
    }

    int irq = -1;
    bool stop{}, failed{};
    EventState* events{};
    Worker** workers{};

    void publish(unsigned index) {
        check(!SharedEvent{events[index]}.publish(), "worker event");
    }

    void fail() {
        __atomic_store_n(&failed, true, __ATOMIC_RELEASE);
        publish(pairs);
    }

    void initialize(uint64_t identity) {
        instance = identity;
        auto r = request(TUNIX_DEVICE_PREPARE);
        check(call(0, r) && r.argument == 0x1000, "dedicated NIC arena");
        auto* registers = reinterpret_cast<void*>(r.mapping[0]);
        auto* arena = reinterpret_cast<void*>(r.mapping[1]);
        check(r.policy == driver_policy, "NIC provider mismatch");
        const auto arena_bytes = r.bytes;
        if (policy == 4) {
            realtek_registers = static_cast<volatile uint8_t*>(registers);
            realtek_arena = static_cast<uint8_t*>(arena);
        }
        irq = r.descriptors[0];
        r = request(TUNIX_DEVICE_ACTIVATE);
        check(call(0, r), "NIC activation");
        r = request(TUNIX_DEVICE_NIC_INFO);
        check(call(0, r) && r.bytes == max_frame && r.argument && !(r.argument & 1) && r.sequence &&
                  r.sequence <= UINT16_MAX,
              "NIC identity and queue capacity");
        mac = r.argument;
        pairs = r.sequence;
        check(r.mapping[0] <= UINT16_MAX && r.mapping[1] <= UINT16_MAX, "NIC descriptor counts");
        const unsigned rx_depth = r.mapping[0], tx_depth = r.mapping[1];
        if (policy == 3) {
            const auto layout = tunix::virtio_net::PairLayout::for_depths(rx_depth, tx_depth);
            check(layout.bytes && arena_bytes == pairs * layout.bytes, "virtio DMA extent");
        }
        workers = static_cast<Worker**>(calloc(pairs, sizeof(*workers)));
        check(workers, "NIC worker index");
        const auto event_count = size_t(pairs) + 1;
        const auto event_bytes = (event_count * sizeof(EventState) + 4095) & ~size_t(4095);
        const int object = tunix_shm_create(event_bytes, O_CLOEXEC);
        check(object >= 0, "private worker event backing");
        events = static_cast<EventState*>(
            mmap(nullptr, event_bytes, PROT_READ | PROT_WRITE, MAP_SHARED, object, 0));
        close(object);
        check(events != MAP_FAILED, "private worker events");
        for (size_t i = 0; i < event_count; ++i)
            new (&events[i]) EventState{};
        for (unsigned i = 0; i < pairs; ++i) {
            auto* storage = malloc(sizeof(Worker));
            check(storage != nullptr, "queue worker storage");
            workers[i] = new (storage) Worker(*this, i, instance);
            check(workers[i]->hardware.initialize<policy>(registers, arena, arena_bytes, i,
                                                          rx_depth, tx_depth),
                  "NIC queue backend");
        }
        r = request(TUNIX_DEVICE_START_IO);
        check(call(0, r), "enable configured RX/TX queues");
        dprintf(
            2,
            "nic: backend=%s DMA-bytes=%llu queue-pairs=%u instance=%llu RX-depth=%u TX-depth=%u\n",
            policy == 4   ? "rtl8169"
            : policy == 3 ? "virtio-net"
                          : "e1000e",
            (unsigned long long)arena_bytes, pairs, (unsigned long long)instance, rx_depth,
            tx_depth);
    }
};

bool Worker::stopped() const {
    return __atomic_load_n(&driver.stop, __ATOMIC_ACQUIRE);
}

SharedEvent Worker::event() {
    return {driver.events[index]};
}

// A single-pair device has exactly one descriptor consumer. Include its IRQ
// directly in that consumer's wait set. The dispatcher fans out only shared
// multi-pair interrupts, where the hardware does not identify a single owner.
bool Worker::wait(uint64_t observed, pollfd* input, uint64_t deadline, bool shared_wait) {
    if (stopped())
        return false;
    if (deadline && deadline != UINT64_MAX && now() >= deadline)
        return false;
    if (irq_pending) {
        auto arm = request(TUNIX_DEVICE_REARM_PENDING);
        if (!call(driver.irq, arm))
            return false;
        irq_pending = false;
    }
    pollfd descriptors[2]{{driver.pairs == 1 ? driver.irq : -1, POLLIN, 0}};
    if (input)
        descriptors[1] = *input;
    bool ready;
    ++waits;
    sample();
    int result;
    if (shared_wait) {
        auto* peer = &shared.notification();
        result = event().wait_many(observed, &peer, 1, descriptors, input ? 2 : 1, deadline, ready,
                                   (waits & 63) != 0 && deadline);
    } else {
        result = event().wait(observed, descriptors, input ? 2 : 1, deadline, ready);
    }
    if (input)
        input->revents = result >= 0 ? descriptors[1].revents : 0;
    if (result >= 0 && descriptors[0].revents) {
        if (descriptors[0].revents & (POLLERR | POLLHUP | POLLNVAL))
            return false;
        irq_pending = true;
        __atomic_fetch_add(&driver.interrupts, uint64_t(1), __ATOMIC_RELAXED);
    }
    return !stopped() && (result >= 0 || errno == EINTR);
}

bool Worker::transmit(const uint8_t* bytes, unsigned size) {
    const auto deadline = now() + 3000000000;
    if (!hardware.submit(raw_tx + 1, bytes, size))
        return false;
    hardware.flush();
    for (;;) {
        const auto observed = event().observe();
        HardwareQueue::Result result{};
        if (hardware.reap(result)) {
            if (result.error || result.request != raw_tx + 1 || result.length != size)
                return false;
            ++raw_tx;
            return true;
        }
        if (hardware.failed() || !wait(observed, nullptr, deadline))
            return false;
    }
}

unsigned Worker::receive(uint8_t* bytes) {
    const auto deadline = now() + 3000000000;
    for (;;) {
        const auto observed = event().observe();
        unsigned size = 0;
        const auto result = hardware.receive(bytes, size);
        hardware.flush();
        if (result == HardwareQueue::Receive::frame) {
            ++raw_rx;
            return size;
        }
        if (result == HardwareQueue::Receive::malformed || !wait(observed, nullptr, deadline))
            return 0;
    }
}

bool Worker::connection(int fd) {
    uint8_t message[max_message]{};
    Header h = first;
    auto* payload = message + header_size;
    put(payload, driver.mac, 6);
    put(payload + 6, max_frame, 2);
    const bool geometry = h.operation == queue_geometry || h.operation == queue_capabilities;
    const bool opening = geometry || h.operation == queue_open;
    const bool extended = h.operation == queue_capabilities;
    h.bytes = extended ? 24 : opening ? 16 : 8;
    shared.allow_tso(extended && driver.policy == 2);
    if (extended)
        put(payload + 16, driver.policy == 2 ? network::nic::tcp4_segmentation : 0, 8);
    if (opening) {
        put(payload + 8, driver.pairs, 2);
        put(payload + 10, index, 2);
        put(payload + 12, 0, 4); // Legacy queue_open retains its reserved field.
        if (geometry) {
            // A records page already backs 64 slots. A deeper hardware ring
            // provides a useful burst target without imposing a software limit.
            constexpr unsigned page_slots = 4096 / sizeof(network::nic::Submission);
            const unsigned rx = driver.policy == 4 ? tunix::rtl8169::rx_descriptors : page_slots;
            put(payload + 12, page_slots, 2);
            put(payload + 14, rx, 2);
        }
    }
    h.operation |= reply;
    encode(message, h);
    if (send(fd, message, header_size + h.bytes, MSG_NOSIGNAL) != ssize_t(header_size + h.bytes))
        return true; // No hardware request was submitted.
    uint64_t last = h.sequence;
    bool shared_client = false;
    unsigned drain_work = 0;
    for (;;) {
        // Capture before every queue scan; a dispatcher IRQ during that scan
        // must prevent the following event wait from sleeping indefinitely.
        const auto observed = event().observe();
        shared.capture();
        if (stopped())
            return true;
        const auto completed = shared.tx + shared.rx + shared.dropped;
        bool saturated = false;
        if (shared_client && (!shared.tick(hardware, saturated) || !shared.flush(fd)))
            return false;
        if (shared_client && driver.pairs == 1 && shared.notification().active()) {
            const auto progress = shared.tx + shared.rx + shared.dropped - completed;
            drain_work += unsigned(progress);
            // Rescan while making progress. At one hardware-ring worth of work
            // also inspect control FDs so a busy client cannot conceal closure.
            if (progress && drain_work < hardware.capacity())
                continue;
            saturated |= progress != 0;
            drain_work = 0;
        }
        pollfd input{fd,
                     short((!shared_client || shared.input() ? POLLIN : 0) |
                           (shared_client && shared.output() ? POLLOUT : 0)),
                     0};
        if (!wait(observed, &input, saturated ? 0 : UINT64_MAX, shared.notification().active()))
            return stopped();
        if (!(input.revents & (POLLIN | POLLHUP | POLLERR)))
            continue;
        if (shared_client && !shared.input())
            continue;
        iovec vector{message, sizeof(message)};
        alignas(cmsghdr) uint8_t ancillary[CMSG_SPACE(4 * sizeof(int))]{};
        msghdr msg{};
        msg.msg_iov = &vector;
        msg.msg_iovlen = 1;
        msg.msg_control = ancillary;
        msg.msg_controllen = sizeof(ancillary);
        const auto bytes = recvmsg(fd, &msg, MSG_DONTWAIT | MSG_CMSG_CLOEXEC);
        if (bytes < 0 && (errno == EINTR || errno == EAGAIN))
            continue;
        int handles[4]{};
        unsigned handle_count = 0;
        for (auto* c = CMSG_FIRSTHDR(&msg); c; c = CMSG_NXTHDR(&msg, c)) {
            if (c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS ||
                c->cmsg_len < CMSG_LEN(0)) {
                msg.msg_flags |= MSG_CTRUNC;
                continue;
            }
            const auto count = (c->cmsg_len - CMSG_LEN(0)) / sizeof(int);
            for (unsigned i = 0; i < count; ++i) {
                int handle;
                memcpy(&handle, CMSG_DATA(c) + i * sizeof(int), sizeof(handle));
                if (handle_count < 4)
                    handles[handle_count++] = handle;
                else {
                    close(handle);
                    msg.msg_flags |= MSG_CTRUNC;
                }
            }
        }
        const bool record = delegated && bytes > 0 &&
                            ((bytes == 1 && message[0] == 0) ||
                             (bytes >= 4 && get(message, 4) == network::nic::version));
        if (record && !msg.msg_flags) {
            shared_client = true;
            const bool okay = shared.control(fd, message, size_t(bytes), handles, handle_count);
            for (unsigned i = 0; i < handle_count; ++i)
                close(handles[i]);
            if (!okay)
                return false;
            continue;
        }
        for (unsigned i = 0; i < handle_count; ++i)
            close(handles[i]);
        if (shared_client && (shared.active() || bytes > 0 || msg.msg_flags))
            return false;
        if (!bytes && !handle_count && !msg.msg_flags)
            return true;
        if (bytes < 0 || handle_count || msg.msg_flags || !decode(message, size_t(bytes), h) ||
            (h.operation & reply) || h.instance != driver.instance || h.sequence <= last)
            return true; // Invalid raw framing closes this idle connection only.
        last = h.sequence;
        if (h.operation == info) {
            put(payload, driver.mac, 6);
            put(payload + 6, max_frame, 2);
            h.bytes = 8;
        } else if (h.operation == raw_nic::transmit) {
            if (!transmit(payload, h.bytes))
                return false;
            h.bytes = 0;
        } else if (h.operation == raw_nic::receive) {
            h.bytes = receive(payload);
            if (!h.bytes)
                return false;
        } else
            return true; // Queue selection is immutable for this connection.
        h.operation |= reply;
        encode(message, h);
        if (send(fd, message, header_size + h.bytes, MSG_NOSIGNAL) !=
            ssize_t(header_size + h.bytes))
            return true; // Raw completion already retired its DMA lease.
    }
}

void Worker::run() {
#if TUNIX_NETWORK_BENCHMARK
    struct Report {
        unsigned index;

        ~Report() {
            network_benchmark::counters("nic", index);
        }
    } report{index};
#endif
    unsigned actual;
#if TUNIX_NETWORK_BENCHMARK
    // Fixed placement belongs only to the explicit comparison fixture. Queue
    // ownership follows this thread, so ordinary workers may migrate freely.
    check(service_benchmark::pin_worker(index, actual), "NIC worker placement");
    const char* placement = "placement verified";
#else
    // This CPU is a startup observation, not an affinity restriction.
    unsigned low, high;
    asm volatile("rdtscp; lfence" : "=a"(low), "=d"(high), "=c"(actual) : : "memory");
    const char* placement = "scheduler-managed";
#endif
    dprintf(2, "nic: instance=%llu queue=%u cpu=%u %s\n", (unsigned long long)driver.instance,
            index, actual, placement);
    __atomic_store_n(&ready, true, __ATOMIC_RELEASE);
    for (;;) {
        const auto observed = event().observe();
        if (stopped())
            return;
        const auto fd = __atomic_load_n(&client, __ATOMIC_ACQUIRE);
        if (fd < 0) {
            if (!wait(observed, nullptr, UINT64_MAX)) {
                if (!stopped())
                    driver.fail();
                return;
            }
            continue;
        }
        if (!connection(fd)) {
            driver.fail();
            return;
        }
        // Make the slot reusable before close publishes EOF to the old peer.
        // A reconnect observing EOF must not spuriously collide with a retired
        // client. Only the local fd is touched after this release.
        __atomic_store_n(&client, -1, __ATOMIC_RELEASE);
        close(fd);
    }
}

// Pending clients have not acquired a queue. Only a bounded first-message parse
// occurs in the dispatcher; it never runs a hardware packet operation or waits
// for peer input. A stalled/malformed connection cannot monopolize the listener.
struct Pending {
    Pending* next;
    int fd;
    bool delegated;
    uint64_t deadline;
};

class Handshakes {
public:
    Pending* first = nullptr;
    unsigned count = 0;

    ~Handshakes() {
        while (first)
            remove(&first);
    }

    bool add(int fd, bool delegated, uint64_t deadline) {
        auto* storage = malloc(sizeof(Pending));
        if (!storage)
            return false;
        first = new (storage) Pending{first, fd, delegated, deadline};
        ++count;
        return true;
    }

    void remove(Pending** link) {
        auto* peer = *link;
        *link = peer->next;
        if (peer->fd >= 0)
            close(peer->fd);
        free(peer);
        --count;
    }
};

bool accept_peer(int listener, Driver& driver, Handshakes& pending, uint64_t now) {
    const int fd = tunix_service_accept(listener, SOCK_NONBLOCK);
    if (fd < 0)
        return errno != EMFILE && errno != ENFILE && errno != ENOMEM && errno != ENOBUFS;
    ucred peer{};
    socklen_t bytes = sizeof(peer);
    tunix_service_peer delegation{};
    socklen_t size = sizeof(delegation);
    const bool delegated = !getsockopt(fd, SOL_SOCKET, TUNIX_SO_SERVICE_PEER, &delegation, &size) &&
                           size == sizeof(delegation) && delegation.role == TU_ROLE_NETWORK &&
                           delegation.flags == TUNIX_SERVICE_PEER_DELEGATED &&
                           delegation.incarnation && delegation.image &&
                           delegation.provider == driver.instance;
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &bytes) || bytes != sizeof(peer) ||
        (peer.uid != 0 && !delegated)) {
        close(fd);
        return true;
    }
    if (pending.add(fd, delegated, now + 5000000000))
        return true;
    close(fd);
    return false;
}

// Returns true once the message has transferred or retired the peer.
bool handle_peer(Pending& p, Driver& driver) {
    uint8_t wire[header_size + 4];
    iovec vector{wire, sizeof(wire)};
    msghdr message{};
    message.msg_iov = &vector;
    message.msg_iovlen = 1;
    // No ancillary buffer: transferred FDs are discarded by recvmsg and
    // MSG_CTRUNC rejects the first message before any queue publication.
    const auto bytes = recvmsg(p.fd, &message, MSG_DONTWAIT | MSG_CMSG_CLOEXEC);
    if (bytes < 0 && (errno == EINTR || errno == EAGAIN))
        return false;
    Header h{};
    unsigned group = 0;
    bool okay =
        bytes > 0 && !message.msg_flags && decode(wire, bytes, h) &&
        h.instance == driver.instance &&
        (h.operation == info || h.operation == queue_open || h.operation == queue_geometry ||
         h.operation == queue_capabilities || h.operation == statistics ||
         h.operation == counters || h.operation == rx_pressure || h.operation == rx_latency ||
         h.operation == moderation);
    if (okay && h.operation == moderation) {
        uint8_t response[header_size + 2]{};
        h.operation |= reply;
        if (p.delegated || !driver.realtek_registers) {
            h.error = p.delegated ? uint32_t(EACCES) : uint32_t(ENOTSUP);
            h.bytes = 0;
        } else {
            auto* reg = reinterpret_cast<volatile uint16_t*>(driver.realtek_registers + 0xe2);
            if (h.bytes == 2)
                *reg = uint16_t(get(wire + header_size, 2));
            const uint16_t value = *reg;
            put(response + header_size, value, 2);
            h.bytes = 2;
        }
        encode(response, h);
        (void)send(p.fd, response, header_size + h.bytes, MSG_DONTWAIT | MSG_NOSIGNAL);
        return true;
    }
    if (okay &&
        (h.operation == counters || h.operation == rx_pressure || h.operation == rx_latency)) {
        const unsigned payload = h.operation == rx_latency ? 72 : 24;
        uint8_t response[header_size + 72]{};
        if (p.delegated || !driver.realtek_registers) {
            h.error = p.delegated ? EACCES : ENOTSUP;
        } else if (h.operation == counters) {
            h.error = driver.counters(response + header_size);
        } else if (h.operation == rx_latency) {
            auto& s = driver.workers[0]->shared;
            auto* out = response + header_size;
            for (unsigned i = 0; i < 8; ++i)
                put(out + i * 8, __atomic_load_n(&s.latency_bins[i], __ATOMIC_RELAXED), 8);
            put(out + 64, __atomic_load_n(&s.max_blocked_ns, __ATOMIC_RELAXED), 8);
        } else if (h.bytes && wire[header_size] > 1) {
            h.error = EINVAL;
        } else {
            auto& s = driver.workers[0]->shared;
            if (h.bytes &&
                (__atomic_load_n(&s.measure_rx, __ATOMIC_RELAXED) & 1) != wire[header_size])
                __atomic_fetch_add(&s.measure_rx, 1ull, __ATOMIC_RELAXED);
            auto* out = response + header_size;
            put(out, __atomic_load_n(&s.rx_blocked, __ATOMIC_RELAXED), 8);
            put(out + 8, __atomic_load_n(&s.full_blocked, __ATOMIC_RELAXED), 8);
            put(out + 16, __atomic_load_n(&s.full_funded, __ATOMIC_RELAXED), 8);
        }
        h.operation |= reply;
        h.bytes = h.error ? 0 : payload;
        encode(response, h);
        (void)send(p.fd, response, header_size + h.bytes, MSG_DONTWAIT | MSG_NOSIGNAL);
        return true;
    }
    if (okay && h.operation == statistics) {
        uint8_t response[header_size + 48]{};
        driver.statistics(response + header_size);
        h.operation |= reply;
        h.bytes = 48;
        encode(response, h);
        (void)send(p.fd, response, sizeof(response), MSG_DONTWAIT | MSG_NOSIGNAL);
        return true;
    }
    if (okay && (h.operation == queue_open || h.operation == queue_geometry ||
                 h.operation == queue_capabilities)) {
        group = get(wire + header_size, 4);
        okay = p.delegated && group < driver.pairs;
    }
    if (okay) {
        auto& w = *driver.workers[group];
        okay = __atomic_load_n(&w.client, __ATOMIC_ACQUIRE) < 0;
        if (!okay && h.operation == info) {
            // The persistent network owner may already hold this queue. MAC
            // and frame size are immutable and need no queue or DMA access.
            uint8_t response[header_size + 8]{};
            h.operation |= reply;
            h.bytes = 8;
            encode(response, h);
            put(response + header_size, driver.mac, 6);
            put(response + header_size + 6, max_frame, 2);
            (void)send(p.fd, response, sizeof(response), MSG_DONTWAIT | MSG_NOSIGNAL);
            return true;
        }
        if (okay) {
            w.first = h;
            w.delegated = p.delegated;
            __atomic_store_n(&w.client, p.fd, __ATOMIC_RELEASE);
            driver.publish(group);
            p.fd = -1;
        }
    }
    return true;
}

}

extern "C" int main(int argc, char** argv, char** env) {
    const char* program = driver_name;
    if (tunix::service::report_version(argc, argv, program))
        return 0;
#if TUNIX_NETWORK_BENCHMARK
    network_benchmark::configure_wait("nic");
#endif
    if (tunix_service_role() != TU_ROLE_NIC)
        return 77;
    if (argc == 2 && !strcmp(argv[1], "--service-bootstrap"))
        for (;;)
            pause();
    check(argc == 3 && !strcmp(argv[1], "--service-device") && env && !*env &&
              geteuid() == tunix::accounts::core::nic,
          "controlled NIC context");
    Driver driver{};
    const auto instance = strtoull(argv[2], nullptr, 10);
    check(instance != 0, "NIC instance");
    driver.initialize(instance);
    const int listener =
        tunix_service_listen(3, "ethernet", SOCK_SEQPACKET | SOCK_NONBLOCK, UINT32_MAX);
    check(listener >= 0, "private NIC listener");
    close(3);
    check(!tunix_cap_enter(), "NIC confinement");
    for (unsigned i = 0; i < driver.pairs; ++i)
        check(!pthread_create(
                  &driver.workers[i]->thread, nullptr,
                  [](void* p) -> void* {
                      static_cast<Worker*>(p)->run();
                      return nullptr;
                  },
                  driver.workers[i]),
              "start NIC worker");
    const auto ready_deadline = now() + 5000000000;
    for (unsigned i = 0; i < driver.pairs; ++i)
        while (!__atomic_load_n(&driver.workers[i]->ready, __ATOMIC_ACQUIRE)) {
            check(now() < ready_deadline, "NIC worker readiness deadline");
            sched_yield();
        }
    const char ready = 1;
    check(write(5, &ready, 1) == 1, "NIC readiness");
    close(5);
    driver.report_link();
    Handshakes pending;
    service::control::PollArray poll_storage;
    uint64_t retry_admission = 0;
    for (;;) {
        const auto observed = SharedEvent{driver.events[driver.pairs]}.observe();
        if (__atomic_load_n(&driver.failed, __ATOMIC_ACQUIRE))
            break;
        driver.report_link();
        const auto stamp = now();
        const bool accepting = stamp >= retry_admission;
        uint64_t deadline = driver.realtek_registers ? driver.next_link_sample : UINT64_MAX;
        if (!accepting && retry_admission < deadline)
            deadline = retry_admission;
        check(poll_storage.reserve(size_t(pending.count) + 3), "NIC dispatcher poll storage");
        auto* fds = poll_storage.data;
        fds[0] = {4, POLLIN, 0};
        fds[1] = {accepting ? listener : -1, POLLIN, 0};
        fds[2] = {driver.pairs > 1 ? driver.irq : -1, POLLIN, 0};
        unsigned n = 3;
        for (auto** link = &pending.first; auto* peer = *link;) {
            if (stamp >= peer->deadline) {
                pending.remove(link);
                continue;
            }
            fds[n++] = {peer->fd, POLLIN, 0};
            if (peer->deadline < deadline)
                deadline = peer->deadline;
            link = &peer->next;
        }
        bool event_ready;
        const auto count =
            SharedEvent{driver.events[driver.pairs]}.wait(observed, fds, n, deadline, event_ready);
        if (count < 0 && errno == EINTR)
            continue;
        check(count >= 0, "NIC dispatcher wait");
        if (fds[0].revents)
            break;
        if (fds[2].revents) {
            auto r = request(TUNIX_DEVICE_STATUS);
            if (!call(driver.irq, r) || r.state != TUNIX_DEVICE_ACTIVE || !r.sequence)
                break;
            const auto sequence = r.sequence;
            r = request(TUNIX_DEVICE_ARM);
            r.argument = sequence;
            if (!call(driver.irq, r))
                break;
            __atomic_fetch_add(&driver.interrupts, uint64_t(1), __ATOMIC_RELAXED);
            for (unsigned i = 0; i < driver.pairs; ++i)
                driver.publish(i);
        }
        unsigned i = 3;
        for (auto** link = &pending.first; auto* peer = *link;) {
            if (fds[i++].revents && handle_peer(*peer, driver))
                pending.remove(link);
            else
                link = &peer->next;
        }
        // The poll snapshot belongs to the old peers. Admit new connections
        // afterward so their readiness always comes from a fresh snapshot.
        if (fds[1].revents & POLLIN) {
            const auto accepted_at = now();
            if (!accept_peer(listener, driver, pending, accepted_at))
                retry_admission = accepted_at + service::control::admission_retry_ns;
        }
    }
    while (pending.first)
        pending.remove(&pending.first);
    __atomic_store_n(&driver.stop, true, __ATOMIC_RELEASE);
    for (unsigned i = 0; i < driver.pairs; ++i)
        driver.publish(i);
    for (unsigned i = 0; i < driver.pairs; ++i)
        check(!pthread_join(driver.workers[i]->thread, nullptr), "join NIC worker");
    // All userspace owners are gone. Kernel revoke additionally withdraws CPU
    // aliases, drains/reset hardware and retires IOMMU/IRQ state before reuse.
    auto r = request(TUNIX_DEVICE_REVOKE);
    const bool revoked = call(0, r);
    uint64_t tx = 0, rx = 0;
    for (unsigned i = 0; i < driver.pairs; ++i) {
        auto& w = *driver.workers[i];
        dprintf(
            2,
            "nic: queue=%u shared-TX=%llu shared-RX=%llu drops=%llu peak-TX=%u waits=%llu instance=%llu\n",
            i, (unsigned long long)w.shared.tx, (unsigned long long)w.shared.rx,
            (unsigned long long)w.shared.dropped, w.shared.peak_tx, (unsigned long long)w.waits,
            (unsigned long long)driver.instance);
        tx += w.raw_tx;
        rx += w.raw_rx;
        if (revoked)
            w.shared.retired();
    }
    dprintf(2, "nic: raw service stopped TX=%llu RX=%llu IRQ=%llu\n", (unsigned long long)tx,
            (unsigned long long)rx, (unsigned long long)driver.interrupts);
    return __atomic_load_n(&driver.failed, __ATOMIC_ACQUIRE) ? 1 : 0;
}
