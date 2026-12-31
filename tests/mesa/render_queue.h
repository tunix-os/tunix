// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <poll.h>
#include <tunix/capability.h>
#include <tunix/render_queue.h>

// Use separate connections. A bad cursor loses just its own context,
// even when a live producer has already filled its submission array.
static int check_queue_retirement(uint64_t provider, uint64_t other_offer) {
    for (unsigned scenario = 0; scenario < 6; ++scenario) {
        struct tunix_render_provider info;
        const int fd = tunix_render_connect(provider, 0, &info);
        CHECK(fd >= 0);
        uint64_t sequence = info.result.sequence;
        struct tunix_render_request request = {.sequence = ++sequence,
                                               .operation = TU_RENDER_OPEN_QUEUE,
                                               .arguments.queue.offer = other_offer};
        struct tunix_render_completion reply;
        CHECK(!tunix_render_exchange(fd, &request, sizeof(request), -1, &reply, NULL));
        CHECK(reply.error == ESTALE);

        struct tunix_render_queue q;
        CHECK(tunix_render_queue_open(&q, fd, &sequence, 0) == 1);
        const uint64_t identity = q.identity;
        if (scenario < 2) {
            // A tail beyond SQ capacity, or a phantom CQ acknowledgement.
            if (scenario)
                __atomic_store_n(&q.local->consumed, 1, __ATOMIC_RELEASE);
            __atomic_store_n(&q.local->published, scenario ? 1 : (uint64_t)q.capacity + 1,
                             __ATOMIC_SEQ_CST);
            CHECK(!tunix_render_queue_kick(identity) || errno == EPIPE);
            // A corrupt local head can itself report CQ readiness. Wait
            // for socket hangup as proof the driver dropped this stream.
            struct pollfd p = {fd, POLLIN, 0};
            CHECK(poll(&p, 1, 5000) == 1 && (p.revents & POLLHUP));
        } else if (scenario >= 4) {
            // A half-closed socket cannot carry the full duplex protocol,
            // even if the peer has not run since the shutdown.
            CHECK(!shutdown(fd, scenario == 4 ? SHUT_RD : SHUT_WR));
            request.sequence = ++sequence;
            CHECK(tunix_render_queue_submit(&q, &request, 1) < 0 && errno == EPIPE);
            CHECK(tunix_render_queue_kick(identity) < 0 && errno == EPIPE);
        } else {
            // Close or narrow the enrolled FD with an unreaped response.
            // Keeping a duplicate alive cannot keep these mappings writable.
            const int alias = dup(fd);
            CHECK(alias >= 0);
            request.sequence = ++sequence;
            CHECK(!tunix_render_queue_submit(&q, &request, 1));
            if (scenario == 2) {
                CHECK(!tunix_fd_rights_limit(fd, TU_RIGHT_READ));
                struct tunix_render_queue denied;
                CHECK(!tunix_render_queue_open(&denied, fd, &sequence, 0) && !denied.view);
            } else {
                CHECK(dup2(alias, fd) == fd);
            }
            CHECK(tunix_render_queue_receive(&q, &reply, 0) < 0 && errno == EPIPE);
            CHECK(tunix_render_queue_kick(identity) < 0 && errno == ENOENT);
            close(alias);
        }
        CHECK(__atomic_load_n(&q.view->state, __ATOMIC_ACQUIRE) == TU_RENDER_QUEUE_CLOSED);
        close(fd);
    }
    return 0;
}

// Exercise the same contract on the CPU and device-backed providers.
// The supplied operation is FD-free and can reuse immutable lane contents.
static int check_render_queue(int fd, const struct tunix_render_provider* info, uint64_t* sequence,
                              const void* operation) {
    CHECK(info->flags & TU_RENDER_QUEUES);
    struct tunix_render_queue q = {0};
    const uint64_t before = *sequence;
    CHECK(!tunix_render_queue_open(&q, fd, sequence, UINT32_MAX) && errno == EOVERFLOW);
    CHECK(!q.view && *sequence == before);

    uint32_t minimum = 0;
    for (int round = 0; round < 2; ++round) {
        CHECK(tunix_render_queue_open(&q, fd, sequence, minimum) == 1);
        CHECK(q.capacity >= minimum && q.capacity && !(q.capacity & (q.capacity - 1)));
        CHECK(mprotect((void*)q.peer, getpagesize(), PROT_READ | PROT_WRITE) < 0);
        CHECK(mprotect((void*)q.view, getpagesize(), PROT_READ | PROT_WRITE) < 0);

        const unsigned count = q.capacity;
        struct tunix_render_request* packets = calloc(count, sizeof(*packets));
        CHECK(packets);
        for (unsigned i = 0; i < count; ++i)
            memcpy(&packets[i], operation, sizeof(*packets));

        // The child has the FD number and cached addresses, but no live
        // mappings or notification authority over the parent's context.
        if (!round) {
            pid_t child = fork();
            CHECK(child >= 0);
            if (!child) {
                packets[0].sequence = *sequence + 1;
                _exit(q.view->state == TU_RENDER_QUEUE_CLOSED &&
                              tunix_render_queue_submit(&q, packets, 1) < 0 && errno == EPIPE &&
                              tunix_render_queue_kick(q.identity) < 0 && errno == ENOENT
                          ? 0
                          : 1);
            }
            int status;
            CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
        }

        // Fill both queues, wrap and cross the driver scheduling quantum.
        // Rejection of one bad opcode is ordered and does not poison later work.
        const unsigned bad = count / 2;
        packets[bad].operation = TU_RENDER_OPEN_QUEUE;
        for (unsigned pass = 0; pass < 3; ++pass) {
            for (unsigned i = 0; i < count; ++i)
                packets[i].sequence = ++*sequence;
            if (pass == 1) {
                // Publish one at a time while the consumer drains. Most
                // appends can share the first notification. The last one
                // must still progress if the consumer has caught up.
                for (unsigned i = 0; i < count; ++i)
                    CHECK(!tunix_render_queue_submit(&q, packets + i, 1));
            } else {
                CHECK(!tunix_render_queue_submit(&q, packets, count));
            }
            CHECK(tunix_render_queue_submit(&q, packets, 1) < 0 && errno == EAGAIN);
            CHECK(tunix_render_queue_close(&q, sequence) < 0 && errno == EBUSY);
            if (!pass && !round) {
                // Leaving a full CQ unread must not stall admission on another connection.
                CHECK(!check_queue_retirement(info->provider, q.identity));
            }
            if (pass == 2) {
                // Roll a full window by one credit at a time, as Mesa does
                // when there is still room in the command lane. Each reply
                // releases precisely the slot the next submission will use.
                for (unsigned i = 0; i < count; ++i) {
                    struct tunix_render_completion result;
                    CHECK(!tunix_render_queue_receive(&q, &result, 0));
                    CHECK(result.sequence == packets[i].sequence &&
                          result.error == (i == bad ? EINVAL : 0));
                    packets[i].sequence = ++*sequence;
                    CHECK(!tunix_render_queue_submit(&q, packets + i, 1));
                }
            }
            for (unsigned i = 0; i < count; ++i) {
                struct tunix_render_completion result;
                if (tunix_render_queue_receive(&q, &result, 1))
                    CHECK(errno == EAGAIN && !tunix_render_queue_receive(&q, &result, 0));
                CHECK(result.sequence == packets[i].sequence &&
                      result.error == (i == bad ? EINVAL : 0));
            }
        }
        free(packets);
        const uint64_t id = q.identity;
        const struct tunix_render_queue_view* old = q.view;
        CHECK(!tunix_render_queue_close(&q, sequence));
        CHECK(!q.view && old->state == TU_RENDER_QUEUE_CLOSED);
        CHECK(tunix_render_queue_kick(id) < 0 && errno == ENOENT);
        minimum = count + 1;
    }
    return 0;
}
