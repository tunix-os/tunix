// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "../init/render_qualification.hpp"
#include <string.h>
#include <sys/mman.h>
#include <tunix/render_memory.h>
#include <tunix/render_queue.h>
#include <tunix/virgl.h>

namespace {
/** Keep both classes of direct render loan mapped across provider loss.
 * No DETACH or RELEASE is sent. Driver death must retire them independently. */
struct VirglRestartProbe {
    struct Loan {
        tunix_display_surface offer{1, sizeof(offer), TU_DISPLAY_ATTACH, -1, 0, 0, 0, 0};
        volatile uint32_t* word{};

        void attach(const void* lane, uint32_t marker) {
            memcpy(&offer.identity, lane, sizeof(offer.identity));
            auto mapping = offer;
            if (tunix_display_mapping(&mapping) || mapping.bytes != unsigned(getpagesize()))
                _exit(4);
            word = reinterpret_cast<volatile uint32_t*>(mapping.address);
            *word = marker;
            __asm__ volatile("sfence" ::: "memory");
            if (*word != marker)
                _exit(5);
        }

        bool withdrawn() {
            // The old VA must point into the client's discard memory. A
            // second attach cannot bind it to the replacement device.
            return !word || (!*word && tunix_display_mapping(&offer) < 0 && errno == EPERM);
        }
    } pixels, storage;

    tunix_render_queue queue{};

    void prepare(int fd, const tunix_render_provider& info) {
        if (info.protocol != TU_VIRGL_PROTOCOL || info.revision != TU_VIRGL_REVISION)
            return;
        RenderProbe submit{fd, info.result.sequence};
        if ((info.flags & TU_RENDER_QUEUES) &&
            tunix_render_queue_open(&queue, fd, &submit.sequence, 0) != 1)
            _exit(12);
        tunix_virgl_request request{};
        request.operation = TU_RENDER_VIRGL_FEATURES;
        const auto caps = submit.exchange(request);
        if (caps.error)
            _exit(6);
        if (!(caps.name & TU_VIRGL_TRANSFER_LANE))
            return;
        const unsigned page = getpagesize();
        int lane_fd;
        request.operation = TU_RENDER_LANE;
        request.arguments.lane.bytes = page;
        submit(request, -1, &lane_fd);
        void* lane = mmap(nullptr, page, PROT_READ | PROT_WRITE, MAP_SHARED, lane_fd, 0);
        close(lane_fd);
        if (lane == MAP_FAILED)
            _exit(7);
        request = {};
        request.operation = TU_RENDER_VIRGL_STREAM;
        submit(request);
        request.operation = TU_RENDER_VIRGL_TRANSFER_LANE;
        request.arguments.lane.bytes = page;
        submit(request);
        pixels.attach(lane, 0x12345678);
        if (caps.name & TU_VIRGL_COHERENT_STORAGE) {
            request = {};
            request.operation = TU_RENDER_VIRGL_STORAGE;
            // VirGL PIPE_BUFFER, R8_UNORM, VERTEX_BUFFER, persistent and coherent.
            request.arguments.image = {0, 64, 1u << 4, page, 1, 1, 1, 0, 0, 6};
            submit(request);
            storage.attach(lane, 0x87654321);
        }
        munmap(lane, page);
        // Leave a response outstanding. Even a completed but unread CQ
        // entry from the old incarnation cannot be reaped after restart.
        if (queue.view) {
            tunix_render_request last{};
            last.sequence = ++submit.sequence;
            last.operation = TU_RENDER_CLEAR; // Unknown name, no pixel access.
            if (tunix_render_queue_submit(&queue, &last, 1))
                _exit(13);
        }
    }

    unsigned mapping_count() const {
        return unsigned(pixels.word != nullptr) + unsigned(storage.word != nullptr);
    }

    void verify() {
        if (!pixels.withdrawn() || !storage.withdrawn())
            _exit(9);
        if (queue.view) {
            tunix_render_completion reply{};
            if (__atomic_load_n(&queue.view->state, __ATOMIC_ACQUIRE) != TU_RENDER_QUEUE_CLOSED ||
                tunix_render_queue_kick(queue.identity) >= 0 || errno != EPIPE ||
                (queue.sent &&
                 (tunix_render_queue_receive(&queue, &reply, 1) >= 0 || errno != EPIPE)))
                _exit(14);
        }
    }
};
}
