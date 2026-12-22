// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/nvme_protocol.hpp>

namespace kernel::nvme {
namespace {
uint16_t u16(const uint8_t* p) {
    return p[0] | uint16_t(p[1]) << 8;
}

uint32_t u32(const uint8_t* p) {
    return u16(p) | uint32_t(u16(p + 2)) << 16;
}

uint64_t u64(const uint8_t* p) {
    return u32(p) | uint64_t(u32(p + 4)) << 32;
}

void text(const uint8_t* p, char* out, size_t length) {
    for (size_t i = 0; i < length; ++i)
        out[i] = p[i] >= 32 && p[i] <= 126 ? char(p[i]) : '?';
    while (length && out[length - 1] == ' ')
        --length;
    out[length] = 0;
}

bool page(uint64_t address) {
    return address && !(address & (page_bytes - 1)) && address <= UINT64_MAX - (page_bytes - 1);
}
}

bool capability(uint64_t cap, uint32_t version, uint64_t bar_bytes, Capability& out) {
    // Select the conventional NVM register and command profile by capability.
    // An inaccessible VS reads all ones; a newer major version alone is valid.
    if (version < 0x10100 || version == UINT32_MAX || !(cap & (1ull << 37)) || ((cap >> 48) & 15))
        return false;
    Capability next;
    next.queue_entries = uint32_t(cap & 65535) + 1;
    if (next.queue_entries < 2)
        return false;
    next.doorbell_stride = 4u << ((cap >> 32) & 15);
    // Queue zero is the admin pair. Admit only complete SQ/CQ pairs; the
    // host may negotiate fewer I/O queues than the BAR can address.
    if (bar_bytes < 0x1004ull + 3ull * next.doorbell_stride)
        return false;
    const auto last_doorbell = (bar_bytes - 0x1004) / next.doorbell_stride;
    const auto pairs = (last_doorbell - 1) / 2;
    next.io_doorbell_pairs = pairs < UINT16_MAX ? uint32_t(pairs) : UINT16_MAX;
    next.transition_ns = (((cap >> 24) & 255) + 1) * 500000000ull;
    out = next;
    return true;
}

bool identify_controller(const uint8_t* p, size_t size, ControllerIdentity& out) {
    if (!p || size != page_bytes || !u32(p + 516) || (p[512] & 15) > 6 || (p[512] >> 4) < 6 ||
        (p[513] & 15) > 4 || (p[513] >> 4) < 4)
        return false;
    ControllerIdentity next;
    text(p + 4, next.serial, 20);
    text(p + 24, next.model, 40);
    next.namespaces = u32(p + 516);
    next.transfer_bytes = max_transfer;
    // MDTS=0 is unlimited by this field. Saturate before shifting hostile bytes.
    if (p[77] && p[77] < __builtin_ctz(max_transfer / page_bytes))
        next.transfer_bytes = page_bytes << p[77];
    next.volatile_cache = p[525] & 1;
    out = next;
    return true;
}

bool identify_namespace(const uint8_t* p, size_t size, const ControllerIdentity& controller,
                        NamespaceIdentity& out) {
    if (!p || size != page_bytes || controller.transfer_bytes < page_bytes ||
        controller.transfer_bytes > max_transfer || (p[26] & 0x90) || p[25] >= 64 || (p[29] & 7) ||
        (p[30] & 1))
        return false; // No extended metadata, protection or shared namespaces.
    // FLBAS bit 4 selects metadata placement. Bits 6:5 extend the LBA format index.
    const unsigned index = (p[26] & 15) | ((p[26] & 0x60) >> 1);
    if (index > p[25])
        return false;
    const auto* format = p + 128 + index * 4;
    if (u16(format) || format[2] >= 32 || !block::supported_sector_bytes(1u << format[2]))
        return false;
    const uint64_t sectors = u64(p), capacity = u64(p + 8), used = u64(p + 16);
    const uint32_t bytes = 1u << format[2];
    if (!sectors || !capacity || capacity > sectors || used > capacity ||
        sectors > UINT64_MAX / bytes)
        return false;
    NamespaceIdentity next;
    // Identify Controller VWC reports whether writes can complete from
    // volatile cache. The NVM Write command supports Force Unit Access.
    next.geometry = {sectors,
                     bytes,
                     controller.transfer_bytes / bytes,
                     !(p[99] & 1),
                     true,
                     controller.volatile_cache ? block::WritePersistence::fua
                                               : block::WritePersistence::nonvolatile};
    for (unsigned i = 0; i < 16; ++i)
        next.nguid[i] = p[104 + i];
    for (unsigned i = 0; i < 8; ++i)
        next.eui64[i] = p[120 + i];
    out = next;
    return true;
}

bool namespace_list(const uint8_t* p, size_t size, uint32_t after, uint32_t* ids, size_t capacity,
                    size_t& count) {
    if (!p || size != page_bytes || !ids || capacity > namespace_ids_per_page ||
        after == UINT32_MAX)
        return false;
    size_t n = 0;
    bool ended = false;
    for (size_t i = 0; i < page_bytes / 4; ++i) {
        const auto id = u32(p + i * 4);
        if (!id) {
            ended = true;
            continue;
        }
        if (ended || id == UINT32_MAX || id <= after || n == capacity)
            return false;
        ++n;
        after = id;
    }
    for (size_t i = 0; i < n; ++i)
        ids[i] = u32(p + i * sizeof(uint32_t));
    count = n;
    return true;
}

bool prps(uint64_t window, uint64_t* lists, unsigned limit, unsigned bytes, Prps& out) {
    if (!page(window) || !bytes || bytes > limit || limit > max_transfer)
        return false;
    const unsigned reserved = list_pages(limit);
    const uint64_t offset = uint64_t(reserved) * page_bytes;
    if (window > UINT64_MAX - offset - (bytes - 1) || (list_pages(bytes) && !lists))
        return false;

    Prps next{window + offset, 0};
    unsigned remaining = (bytes - 1) / page_bytes;
    if (remaining == 1) {
        next.second = next.first + page_bytes;
    } else if (remaining) {
        next.second = window;
        uint64_t address = next.first;
        constexpr unsigned entries = page_bytes / sizeof(uint64_t);
        for (unsigned n = 0; remaining; ++n) {
            const unsigned data = remaining > entries ? entries - 1 : remaining;
            for (unsigned i = 0; i < data; ++i) {
                address += page_bytes;
                lists[i] = address;
            }
            remaining -= data;
            if (remaining)
                lists[entries - 1] = window + (n + 1) * page_bytes;
            lists += entries;
        }
    }
    out = next;
    return true;
}

bool encode_io(uint32_t nsid, uint16_t cid, const block::Geometry& geometry,
               const block::Request& request, const Prps& data, Command& out) {
    if (!nsid || nsid == UINT32_MAX || block::validate(geometry, request) != block::Error::none ||
        request.sectors > 65536 || request.bytes > max_transfer)
        return false;
    const bool flush = request.operation == block::Operation::flush;
    if (flush ? (data.first || data.second)
              : (!page(data.first) ||
                 (request.bytes > page_bytes ? !page(data.second) : data.second != 0)))
        return false;
    Command next;
    next.words[0] = uint32_t(cid) << 16 | (flush                                          ? 0
                                           : request.operation == block::Operation::write ? 1
                                                                                          : 2);
    next.words[1] = nsid;
    next.words[6] = uint32_t(data.first);
    next.words[7] = uint32_t(data.first >> 32);
    next.words[8] = uint32_t(data.second);
    next.words[9] = uint32_t(data.second >> 32);
    if (!flush) {
        next.words[10] = uint32_t(request.lba);
        next.words[11] = uint32_t(request.lba >> 32);
        // NVM Read/Write CDW12 contains zero-based NLB [15:0] and FUA [30].
        next.words[12] = (request.sectors - 1) | (request.fua ? 1u << 30 : 0);
    }
    out = next;
    return true;
}
}

namespace kernel::nvme {
QueueLayout queue_layout(unsigned mqes_entries, unsigned slot_pages, uint64_t budget_pages) {
    QueueLayout best;
    unsigned lo = 2, hi = mqes_entries;
    if (hi > UINT16_MAX + 1u || !slot_pages)
        return best;
    while (lo <= hi) {
        const unsigned depth = lo + (hi - lo) / 2;
        const unsigned sq = (depth * sizeof(Command) + page_bytes - 1) / page_bytes;
        const unsigned cq = (depth * sizeof(Completion) + page_bytes - 1) / page_bytes;
        const uint64_t pages = sq + cq + uint64_t(depth) * slot_pages;
        if (pages <= budget_pages && pages <= UINT32_MAX) {
            best = {depth, sq, sq + cq, unsigned(pages)};
            lo = depth + 1;
        } else {
            hi = depth - 1;
        }
    }
    return best;
}

bool QueueState::initialize(unsigned depth, uint16_t qid) {
    if (depth_ || depth < 2 || depth > UINT16_MAX + 1u || !entries_.allocate(depth))
        return false;
    depth_ = depth;
    qid_ = qid;
    return true;
}

bool QueueState::reserve(uint16_t cid, uint16_t& at) {
    if (!depth_ || failed_ || cid >= depth_ || entries_[cid].live ||
        (tail_ + 1) % depth_ == sq_head_)
        return false;
    at = tail_;
    entries_[tail_].slot_cid = cid;
    entries_[cid].consumed = false;
    tail_ = (tail_ + 1) % depth_;
    entries_[cid].live = true;
    ++outstanding_;
    return true;
}

bool QueueState::complete(const Completion& entry) {
    // A phase mismatch is simply an unproduced entry, not corruption.
    if (!depth_ || failed_ || bool(entry.status & 1) != phase_)
        return false;
    if (entry.reserved || entry.sq_id != qid_ || entry.sq_head >= depth_ || entry.cid >= depth_ ||
        !entries_[entry.cid].live ||
        (entry.sq_head + depth_ - sq_head_) % depth_ > (tail_ + depth_ - sq_head_) % depth_) {
        failed_ = true;
        return false;
    }
    bool consumed = entries_[entry.cid].consumed;
    for (unsigned at = sq_head_; at != entry.sq_head; at = (at + 1) % depth_)
        consumed |= entries_[at].slot_cid == entry.cid;
    if (!consumed) {
        failed_ = true;
        return false;
    }
    for (unsigned at = sq_head_; at != entry.sq_head; at = (at + 1) % depth_)
        entries_[entries_[at].slot_cid].consumed = true;
    sq_head_ = entry.sq_head;
    entries_[entry.cid].live = false;
    --outstanding_;
    if (++cq_head_ == depth_) {
        cq_head_ = 0;
        phase_ = !phase_;
    }
    return true;
}
}
