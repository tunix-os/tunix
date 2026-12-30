// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <tunix/render.h>
#include <errno.h>

namespace tunix::render {
/** Frozen during provider startup. Describe the *negotiated* device, including
 * optional storage paths. One backend may support several unrelated devices. */
struct Capabilities {
    uint64_t protocol;
    uint32_t revision, flags;
    uint64_t imports, exports;

    /// Prepare the first reply. No descriptor, shared lane or device access
    /// is necessary. A rejected request gets only the completion prefix.
    int identify(const tunix_render_request& request, uint64_t provider, uint64_t context,
                 tunix_render_provider& out) const {
        if (!provider || !context || !protocol || !revision || request.sequence != 1 ||
            request.operation != TU_RENDER_IDENTIFY || request.reserved)
            return EINVAL;
        const auto& ask = request.arguments.identify;
        if (ask.version != TU_RENDER_PROVIDER_VERSION || ask.size < sizeof(out))
            return EPROTONOSUPPORT;
        out = {{request.sequence, 0, 0},
               TU_RENDER_PROVIDER_VERSION,
               sizeof(out),
               provider,
               context,
               protocol,
               revision,
               flags,
               imports,
               exports};
        return 0;
    }
};

/** Access only under the queue lock. The shared word is an advisory copy for
 * the client. No authority, descriptor lifetime or driver decision depends on it. */
struct RenderTimeline {
    tunix_render_status* status{};
    uint64_t submitted{}, retired{};
    bool lost{};

    bool submit(uint64_t sequence) {
        if (lost || sequence <= submitted || sequence == UINT64_MAX)
            return false;
        submitted = sequence;
        return true;
    }

    /// Call in submission order only, after confirmed device completion.
    bool finish(uint64_t sequence, bool failed) {
        if (sequence <= retired || sequence > submitted)
            return false;
        retired = sequence;
        lost |= failed;
        if (status)
            __atomic_store_n(&status->completed, lost ? UINT64_MAX : retired, __ATOMIC_SEQ_CST);
        return true;
    }
};
}
