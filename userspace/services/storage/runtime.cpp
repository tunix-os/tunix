// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "runtime.hpp"
#include "policy.hpp"
#include "protocol.hpp"
#include "sources.hpp"
#include "../control_packet.hpp"
#include "../control_runtime.hpp"
#include "../shared_event.hpp"
#include "../user/client.hpp"
#include <tunix/storage_service.h>
#include <tunix/capability.h>
#include <tunix/network_service.h>
#include <tunix/login.h>
#include <tunix/user_service.h>
#include <tunix/ipc.h>
#include <pthread.h>
#include <poll.h>
#include <time.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <new>

namespace service::storage {
namespace {
constexpr uint64_t idle_ns = 30000000000ull;
enum class Phase : unsigned { reading, queued, executing, complete, replying };

struct Conversation {
    int fd = -1, proof = -1, result = -1;
    Phase phase = Phase::reading;
    Conversation* next_client = nullptr; ///< Owned by the dispatch thread.
    Conversation** job_link = nullptr;
    Conversation* next_job = nullptr; ///< Protected by the job queue lock.
    tunix_login_peer peer{};
    tunix_service_peer service{};
    tunix_storage_service_request request{};
    tunix_storage_service_reply reply{};
    uint64_t next = 1, deadline = 0;
};

struct Runtime {
    Policy policy;
    uint64_t incarnation = 0;
    bool ready = false, stopping = false;
    Sources sources;
    Conversation* clients = nullptr;
    unsigned count = 0;
    control::Jobs<Conversation> jobs;
    pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    pthread_cond_t available = PTHREAD_COND_INITIALIZER;
    tunix::service::EventState* completion = nullptr;
};

uint64_t now() {
    timespec time{};
    return clock_gettime(CLOCK_MONOTONIC, &time)
               ? 0
               : uint64_t(time.tv_sec) * 1000000000 + time.tv_nsec;
}

void retire(Runtime& runtime, Conversation*& link) {
    auto* client = link;
    link = client->next_client;
    --runtime.count;
    const int descriptors[]{client->fd, client->proof, client->result};
    for (int fd : descriptors)
        if (fd >= 0)
            close(fd);
    explicit_bzero(client->request.password, sizeof(client->request.password));
    client->~Conversation();
    free(client);
}

bool accept(Runtime& runtime, int listener, control::PollArray& events) {
    if (!events.reserve(size_t(runtime.count) + 3))
        return false;
    int fd = tunix_service_accept(listener, SOCK_NONBLOCK | SOCK_CLOEXEC);
    if (fd < 0)
        return errno == EAGAIN || errno == EINTR;
    void* memory = malloc(sizeof(Conversation));
    if (!memory) {
        close(fd);
        return false;
    }
    auto* client = new (memory) Conversation{};
    client->fd = fd;
    client->deadline = now() + idle_ns;
    client->next_client = runtime.clients;
    runtime.clients = client;
    ++runtime.count;

    socklen_t bytes = sizeof(client->peer);
    if (getsockopt(fd, SOL_SOCKET, TUNIX_SO_LOGIN_PEER, &client->peer, &bytes) ||
        bytes != sizeof(client->peer) || client->peer.version != TUNIX_LOGIN_VERSION ||
        client->peer.size != sizeof(client->peer) || !client->peer.process) {
        retire(runtime, runtime.clients);
        return true;
    }
    bytes = sizeof(client->service);
    tunix_storage_request proof{};
    proof.version = TUNIX_STORAGE_VERSION;
    proof.size = sizeof(proof);
    proof.operation = TU_STORAGE_REQUESTER_PROOF;
    proof.handle = fd;
    client->proof = tunix_storage_control(&proof);
    if (client->proof < 0 ||
        tunix_fd_rights_limit(client->proof, TU_RIGHT_IOCTL | TU_RIGHT_TRANSFER) ||
        getsockopt(fd, SOL_SOCKET, TUNIX_SO_SERVICE_PEER, &client->service, &bytes) ||
        bytes != sizeof(client->service)) {
        const auto error = errno;
        retire(runtime, runtime.clients);
        return error != EMFILE && error != ENFILE && error != ENOMEM;
    }
    return true;
}

void reply(Runtime& runtime, Conversation& client, int error = 0) {
    client.reply = {TUNIX_STORAGE_SERVICE_VERSION,
                    sizeof(client.reply),
                    client.request.sequence,
                    error,
                    __atomic_load_n(&runtime.ready, __ATOMIC_ACQUIRE) ? 1u : 0u,
                    client.request.device};
}

int inspect(int handle, tunix_storage_info& info, uint32_t number = 0,
            uint64_t* selected_sectors = nullptr) {
    tunix_storage_request request{};
    request.version = TUNIX_STORAGE_VERSION;
    request.size = sizeof(request);
    request.operation = TU_STORAGE_INSPECT;
    request.handle = handle;
    const int snapshot = tunix_storage_control(&request);
    if (snapshot < 0)
        return errno;
    int error = 0;
    if (read(snapshot, &info, sizeof(info)) != sizeof(info) ||
        info.version != TUNIX_STORAGE_VERSION || info.size != sizeof(info)) {
        error = EPROTO;
    } else if (selected_sectors) {
        *selected_sectors = info.sectors;
        if (number) {
            error = ENOENT;
            // Stream the immutable rows. A bounded read is a batching choice,
            // independent of the number of partitions on the disk.
            tunix_storage_partition rows[16];
            for (unsigned left = info.count; left && error == ENOENT;) {
                const unsigned count = left < 16 ? left : 16;
                if (read(snapshot, rows, count * sizeof(rows[0])) !=
                    ssize_t(count * sizeof(rows[0]))) {
                    error = EPROTO;
                    break;
                }
                for (unsigned i = 0; i < count; ++i)
                    if (rows[i].number == number) {
                        *selected_sectors = rows[i].sectors;
                        error = 0;
                        break;
                    }
                left -= count;
            }
        }
    }
    close(snapshot);
    return error;
}

// Only the original init supervisor can enroll already scoped kernel handles.
// All source writes finish before ready's release publication. Workers then see
// an immutable array, with no broker lock on the request/data admission path.
void bootstrap(Runtime& runtime, Conversation& client, control::Received& received) {
    const auto& r = client.request;
    const auto& peer = client.service;
    if (peer.role != TU_ROLE_INIT || peer.flags != TUNIX_SERVICE_PEER_SUPERVISOR ||
        peer.provider != runtime.incarnation || __atomic_load_n(&runtime.ready, __ATOMIC_ACQUIRE) ||
        r.kind || r.partition || r.access || r.first || r.sectors || r.slots[0] || r.slots[1] ||
        r.password[0]) {
        reply(runtime, client, EPERM);
        return;
    }
    if (r.operation == TU_STORAGE_BROKER_FINISH) {
        if (received.count || r.device) {
            reply(runtime, client, EINVAL);
            return;
        }
        __atomic_store_n(&runtime.ready, true, __ATOMIC_RELEASE);
        reply(runtime, client);
        return;
    }
    if (received.count != 1 || !r.device) {
        reply(runtime, client, EINVAL);
        return;
    }
    auto& sources = runtime.sources;
    if (sources.find(r.device)) {
        reply(runtime, client, EEXIST);
        return;
    }
    tunix_storage_info info{};
    const int error = inspect(received.descriptors[0], info);
    if (error || info.device != r.device) {
        reply(runtime, client, error ? error : EPERM);
        return;
    }
    if (const auto error = sources.add({r.device, received.descriptors[0]})) {
        reply(runtime, client, error);
        return;
    }
    received.take();
    reply(runtime, client);
}

// Hold the narrowed handle while checking the other enrolled disks. IO is
// requested only after uniqueness is established, so duplicate IDs cause no writes.
int selector_data(Runtime& runtime, const tunix_storage_service_request& request, int& result) {
    int handle = -1, error = ENOENT;
    for (const auto& candidate : runtime.sources) {
        tunix_storage_request narrow{};
        narrow.version = TUNIX_STORAGE_VERSION;
        narrow.size = sizeof(narrow);
        narrow.operation = request.kind == TU_STORAGE_BROKER_LABEL_DATA ? TU_STORAGE_NARROW_LABEL
                           : request.kind == TU_STORAGE_BROKER_PARTUUID_DATA
                               ? TU_STORAGE_NARROW_PARTUUID
                               : TU_STORAGE_NARROW_UUID;
        narrow.handle = candidate.handle;
        narrow.device = candidate.device;
        narrow.rights = request.access;
        narrow.partition = request.partition;
        memcpy(narrow.slots, request.slots, sizeof(narrow.slots));
        const int match = tunix_storage_control(&narrow);
        if (match < 0) {
            if (errno == ENOENT)
                continue;
            error = errno;
            break;
        }
        if (handle >= 0) {
            close(match);
            error = EEXIST;
            break;
        }
        handle = match;
        error = 0;
    }
    if (!error) {
        tunix_storage_request io{};
        io.version = TUNIX_STORAGE_VERSION;
        io.size = sizeof(io);
        io.operation = TU_STORAGE_IO;
        io.handle = handle;
        io.flags = request.access;
        result = tunix_storage_control(&io);
        if (result < 0)
            error = errno;
    }
    if (handle >= 0)
        close(handle);
    return error;
}

void execute(Runtime& runtime, Conversation& client) {
    const auto& r = client.request;
    unsigned rights =
        r.kind == TU_STORAGE_BROKER_EDIT ? TU_STORAGE_LAYOUT | TU_STORAGE_LAYOUT_META
        : (r.kind == TU_STORAGE_BROKER_PROBE || r.kind == TU_STORAGE_BROKER_LAYOUT_READ)
            ? unsigned(TU_STORAGE_PROBE)
            : r.access;
    if (!__atomic_load_n(&runtime.ready, __ATOMIC_ACQUIRE)) {
        reply(runtime, client, EAGAIN);
        return;
    }
    // A live foreground compositor may request the much narrower media
    // operation. The kernel checks the accepted peer and chooses the volume
    // and target. No raw descriptor or general mount authority is released.
    if (r.kind == TU_STORAGE_BROKER_MEDIA && r.operation == TU_STORAGE_BROKER_OPEN) {
        const unsigned needed = (r.access & TU_STORAGE_WRITE) ? 2 : (r.access ? 1 : 0);
        if (runtime.policy.removable < needed) {
            reply(runtime, client, EPERM);
            return;
        }
        tunix_storage_request ticket{};
        ticket.version = TUNIX_STORAGE_VERSION;
        ticket.size = sizeof(ticket);
        ticket.operation = TU_STORAGE_AUTHORIZE_MEDIA;
        ticket.handle = client.proof;
        ticket.device = r.device;
        ticket.flags = r.access;
        ticket.first = r.first;
        client.result = tunix_storage_control(&ticket);
        reply(runtime, client, client.result < 0 ? errno : 0);
        return;
    }
    // The dispatcher already validated kind and shape before queueing.
    if (r.operation != TU_STORAGE_BROKER_OPEN || !runtime.policy.permits(client.peer.uid, rights)) {
        reply(runtime, client, EPERM);
        return;
    }
    // Verify authentication through the exact delegated account-provider snapshot.
    // The immutable leaf proof has no transport references or read side effects;
    // the account worker cannot consume this storage client's request stream.
    users::Client accounts;
    tunix_user_request authorize{};
    tunix_user_reply authorization{};
    authorize.operation = TU_USER_STORAGE_AUTHORIZE;
    memcpy(authorize.password, r.password, sizeof(authorize.password));
    int error = accounts.connect(6) || accounts.call(authorize, authorization, 30000, client.proof)
                    ? errno
                    : authorization.error;
    explicit_bzero(authorize.password, sizeof(authorize.password));
    if (!error &&
        (authorization.session != client.peer.process || authorization.uid != client.peer.uid ||
         authorization.terminal != client.peer.terminal ||
         authorization.generation != client.peer.generation))
        error = EPERM;
    if (error) {
        reply(runtime, client, error);
        return;
    }
    if (r.kind == TU_STORAGE_BROKER_UUID_DATA || r.kind == TU_STORAGE_BROKER_LABEL_DATA ||
        r.kind == TU_STORAGE_BROKER_PARTUUID_DATA) {
        error = selector_data(runtime, r, client.result);
        reply(runtime, client, error);
        return;
    }
    const auto* source = runtime.sources.find(r.device);
    if (!source) {
        reply(runtime, client, ENODEV);
        return;
    }
    tunix_storage_info info{};
    uint64_t sectors = 0;
    error = inspect(source->handle, info, r.partition, &sectors);
    if (!error && (r.first >= sectors || (r.sectors && r.sectors > sectors - r.first)))
        error = EINVAL;
    if (error) {
        reply(runtime, client, error);
        return;
    }
    tunix_storage_request narrow{};
    narrow.version = TUNIX_STORAGE_VERSION;
    narrow.size = sizeof(narrow);
    narrow.operation = TU_STORAGE_NARROW;
    narrow.handle = source->handle;
    narrow.rights = rights;
    narrow.device = r.device;
    narrow.partition = r.partition;
    narrow.first = r.first;
    narrow.sectors = r.sectors ? r.sectors : sectors - r.first;
    narrow.slots[0] = r.slots[0];
    narrow.slots[1] = r.slots[1];
    int handle = tunix_storage_control(&narrow);
    if (handle < 0) {
        reply(runtime, client, errno);
        return;
    }
    narrow = {};
    narrow.version = TUNIX_STORAGE_VERSION;
    narrow.size = sizeof(narrow);
    narrow.handle = handle;
    narrow.operation = r.kind == TU_STORAGE_BROKER_EDIT          ? TU_STORAGE_EDIT
                       : r.kind == TU_STORAGE_BROKER_LAYOUT_READ ? TU_STORAGE_LAYOUT_VIEW
                       : r.kind == TU_STORAGE_BROKER_PROBE       ? TU_STORAGE_INSPECT
                                                                 : TU_STORAGE_IO;
    narrow.flags = r.access;
    client.result = tunix_storage_control(&narrow);
    error = client.result < 0 ? errno : 0;
    close(handle);
    reply(runtime, client, error);
}

// Return false only once neither a worker nor the queue owns the client.
// The queue lock decides whether the dispatcher can cancel a request or a
// worker already owns it. Finish executing jobs without the client socket.
bool disconnect(Runtime& runtime, Conversation& client) {
    close(client.fd);
    client.fd = -1;
    pthread_mutex_lock(&runtime.lock);
    const auto phase = __atomic_load_n(&client.phase, __ATOMIC_ACQUIRE);
    if (phase == Phase::queued)
        runtime.jobs.remove(client);
    pthread_mutex_unlock(&runtime.lock);
    return phase == Phase::executing;
}

bool dispatch(Runtime& runtime, Conversation& client, short event) {
    if (!event || client.fd < 0)
        return true;
    const auto phase = __atomic_load_n(&client.phase, __ATOMIC_ACQUIRE);
    if (event & (POLLHUP | POLLERR | POLLNVAL))
        return disconnect(runtime, client);
    if (phase == Phase::reading && (event & POLLIN)) {
        control::Received received;
        const auto bytes =
            control::receive(client.fd, &client.request, sizeof(client.request), received);
        if (bytes < 0 && (errno == EAGAIN || errno == EINTR))
            return true;
        if (bytes != sizeof(client.request) || !valid(client.request, client.next, received.count))
            return false;
        ++client.next;
        if (client.request.operation == TU_STORAGE_BROKER_BOOTSTRAP ||
            client.request.operation == TU_STORAGE_BROKER_FINISH) {
            bootstrap(runtime, client, received);
            __atomic_store_n(&client.phase, Phase::replying, __ATOMIC_RELEASE);
        } else if (client.request.operation == TU_STORAGE_BROKER_STATUS) {
            reply(runtime, client);
            __atomic_store_n(&client.phase, Phase::replying, __ATOMIC_RELEASE);
        } else {
            pthread_mutex_lock(&runtime.lock);
            __atomic_store_n(&client.phase, Phase::queued, __ATOMIC_RELEASE);
            runtime.jobs.push(client);
            pthread_cond_signal(&runtime.available);
            pthread_mutex_unlock(&runtime.lock);
        }
    } else if (phase == Phase::replying && (event & POLLOUT)) {
        const auto sent =
            control::send(client.fd, &client.reply, sizeof(client.reply), client.result);
        if (sent < 0 && (errno == EAGAIN || errno == EINTR))
            return true;
        if (sent != sizeof(client.reply))
            return false;
        if (client.result >= 0)
            close(client.result);
        client.result = -1;
        explicit_bzero(client.request.password, sizeof(client.request.password));
        client.deadline = now() + idle_ns;
        __atomic_store_n(&client.phase, Phase::reading, __ATOMIC_RELEASE);
    }
    return true;
}

void* worker(void* pointer) {
    auto& runtime = *static_cast<Runtime*>(pointer);
    for (;;) {
        pthread_mutex_lock(&runtime.lock);
        while (!runtime.stopping && runtime.jobs.empty())
            pthread_cond_wait(&runtime.available, &runtime.lock);
        if (runtime.stopping) {
            pthread_mutex_unlock(&runtime.lock);
            return nullptr;
        }
        auto* selected = runtime.jobs.pop();
        __atomic_store_n(&selected->phase, Phase::executing, __ATOMIC_RELEASE);
        pthread_mutex_unlock(&runtime.lock);
        execute(runtime, *selected);
        explicit_bzero(selected->request.password, sizeof(selected->request.password));
        __atomic_store_n(&selected->phase, Phase::complete, __ATOMIC_RELEASE);
        tunix::service::SharedEvent{*runtime.completion}.publish();
    }
}
}

int run(uint64_t incarnation) {
    void* memory = malloc(sizeof(Runtime));
    if (!memory)
        return ENOMEM;
    auto& runtime = *new (memory) Runtime{};

    struct Cleanup {
        Runtime& value;

        ~Cleanup() {
            while (value.clients)
                retire(value, value.clients);
            value.~Runtime();
            free(&value);
        }
    } cleanup{runtime};

    runtime.incarnation = incarnation;
    int error = runtime.policy.load();
    if (error)
        return error;
    const int shared = tunix_shm_create(4096, O_CLOEXEC);
    if (shared < 0)
        return errno;
    runtime.completion = static_cast<tunix::service::EventState*>(
        mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, shared, 0));
    const int map_error = errno;
    close(shared);
    if (runtime.completion == MAP_FAILED)
        return map_error;
    new (runtime.completion) tunix::service::EventState{};
    int listener = tunix_service_listen(3, "storage", SOCK_SEQPACKET | SOCK_NONBLOCK, UINT32_MAX);
    if (listener < 0) {
        error = errno;
        munmap(runtime.completion, 4096);
        return error;
    }
    control::Workers threads;
    error = threads.start(runtime.policy.workers, worker, &runtime);
    if (!error && write(5, "\1", 1) != 1)
        error = EIO;
    close(5);
    control::PollArray events;
    uint64_t retry_admission = 0;
    while (!error) {
        const auto observed = tunix::service::SharedEvent{*runtime.completion}.observe();
        const auto time = now();
        uint64_t deadline = time + idle_ns;
        if (retry_admission > time)
            deadline = retry_admission;
        events.data[0] = {4, POLLIN, 0};
        events.data[1] = {retry_admission > time ? -1 : listener, POLLIN, 0};
        unsigned used = 2;
        for (auto** link = &runtime.clients; auto* client = *link;) {
            auto phase = __atomic_load_n(&client->phase, __ATOMIC_ACQUIRE);
            if (phase == Phase::complete) {
                if (client->fd < 0) {
                    retire(runtime, *link);
                    continue;
                }
                __atomic_store_n(&client->phase, Phase::replying, __ATOMIC_RELEASE);
                phase = Phase::replying;
            }
            if (client->fd < 0) {
                link = &client->next_client;
                continue;
            }
            const bool waiting = phase == Phase::reading || phase == Phase::replying;
            if (waiting && time >= client->deadline) {
                retire(runtime, *link);
                continue;
            }
            if (waiting && client->deadline < deadline)
                deadline = client->deadline;
            const short interest = phase == Phase::reading    ? POLLIN
                                   : phase == Phase::replying ? POLLOUT
                                                              : 0;
            events.data[used++] = {client->fd, interest, 0};
            link = &client->next_client;
        }
        bool completed = false;
        const auto result = tunix::service::SharedEvent{*runtime.completion}.wait(
            observed, events.data, used, deadline, completed);
        if (result < 0) {
            if (errno == EINTR)
                continue;
            error = errno;
            break;
        }
        if (events.data[0].revents & (POLLIN | POLLHUP | POLLERR))
            break;
        unsigned idx = 2;
        for (auto** link = &runtime.clients; auto* client = *link;) {
            if (client->fd >= 0 && !dispatch(runtime, *client, events.data[idx++].revents))
                retire(runtime, *link);
            else
                link = &client->next_client;
        }
        // Admission follows dispatch so adding a connection cannot change the
        // order of the poll snapshot. One accept per pass keeps clients moving.
        if ((events.data[1].revents & POLLIN) && !accept(runtime, listener, events))
            retry_admission = now() + control::admission_retry_ns;
    }
    close(listener);
    pthread_mutex_lock(&runtime.lock);
    runtime.stopping = true;
    pthread_cond_broadcast(&runtime.available);
    pthread_mutex_unlock(&runtime.lock);
    const int joined = threads.join();
    if (!error)
        error = joined;
    munmap(runtime.completion, 4096);
    return error;
}
}
