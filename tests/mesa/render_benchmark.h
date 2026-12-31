// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

// Keep the command, context, lane and GPU fence identical across transports.
// Every command references the same immutable NOP. The last GPU completion,
// not the last queue response, ends each sample. Setup and reports are cold.
static int benchmark_queue(struct RenderProbe* probe, struct tunix_virgl_request request,
                           struct tunix_render_status* status, int events) {
    enum { commands = 2048, passes = 5 };

    const unsigned widths[] = {0, 1, 4, 32, 128}; // Zero selects the packet exchange.
    for (size_t i = 0; i < sizeof(widths) / sizeof(*widths); ++i) {
        const unsigned width = widths[i];
        const unsigned batch = width ? width : 1;
        struct tunix_render_queue queue;
        if (width)
            CHECK(tunix_render_queue_open(&queue, probe->fd, &probe->sequence, width) == 1);
        struct tunix_virgl_request* requests = calloc(batch, sizeof(*requests));
        CHECK(requests && commands % batch == 0);
        for (unsigned j = 0; j < batch; ++j)
            requests[j] = request;
        for (unsigned pass = 0; pass <= passes; ++pass) {
            if (events)
                __atomic_store_n(&status->wake_at, probe->sequence + commands, __ATOMIC_SEQ_CST);
            const uint64_t start = benchmark_ns(CLOCK_MONOTONIC);
            const uint64_t cpu = benchmark_ns(CLOCK_THREAD_CPUTIME_ID);
            for (unsigned n = 0; n < commands; n += batch) {
                if (!width) {
                    CHECK(!render_request(probe, request, 0, NULL, NULL));
                    continue;
                }
                for (unsigned j = 0; j < batch; ++j)
                    requests[j].sequence = ++probe->sequence;
                CHECK(!tunix_render_queue_submit(&queue, requests, batch));
                for (unsigned j = 0; j < batch; ++j) {
                    struct tunix_render_completion reply;
                    CHECK(!tunix_render_queue_receive(&queue, &reply, 0));
                    CHECK(!reply.error && reply.sequence == requests[j].sequence);
                }
            }
            CHECK(!probe_completion(status, probe->sequence, events));
            const uint64_t used = benchmark_ns(CLOCK_THREAD_CPUTIME_ID) - cpu;
            const uint64_t elapsed = benchmark_ns(CLOCK_MONOTONIC) - start;
            if (pass)
                printf("render NOP batch=%u sample=%u count=%u ns=%llu cpu_ns=%llu\n", width, pass,
                       commands, (unsigned long long)elapsed, (unsigned long long)used);
        }
        free(requests);
        if (width)
            CHECK(!tunix_render_queue_close(&queue, &probe->sequence));
    }
    return 0;
}
