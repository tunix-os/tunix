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
    // NVMe 1.4c core register profile also exists on NVM-capable 2.x devices.
    // Require 4-KiB pages and the conventional NVM CSS; extended features remain off.
    if ((version >> 16) < 1 || (version >> 16) > 2 ||
        ((version >> 16) == 1 && ((version >> 8) & 255) < 1) || !(cap & (1ull << 37)) ||
        ((cap >> 48) & 15))
        return false;
    Capability next;
    next.queue_entries = uint32_t(cap & 65535) + 1;
    if (next.queue_entries < 2)
        return false;
    if (next.queue_entries > max_queue_depth)
        next.queue_entries = max_queue_depth;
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
    if (p[77] && p[77] < 6)
        next.transfer_bytes = page_bytes << p[77];
    next.volatile_cache = p[525] & 1;
    out = next;
    return true;
}

bool identify_namespace(const uint8_t* p, size_t size, const ControllerIdentity& controller,
                        NamespaceIdentity& out) {
    if (!p || size != page_bytes || controller.transfer_bytes < page_bytes ||
        controller.transfer_bytes > max_transfer || (p[26] & 0xf0) || p[25] > 15 ||
        (p[26] & 15) > p[25] || (p[29] & 7) || (p[30] & 1))
        return false; // No metadata, extended LBA indices, protection or shared namespaces.
    const auto* format = p + 128 + (p[26] & 15) * 4;
    if (u16(format) || (format[2] != 9 && format[2] != 12))
        return false;
    const uint64_t sectors = u64(p), capacity = u64(p + 8), used = u64(p + 16);
    const uint32_t bytes = 1u << format[2];
    if (!sectors || !capacity || capacity > sectors || used > capacity ||
        sectors > UINT64_MAX / bytes)
        return false;
    NamespaceIdentity next;
    next.geometry = {sectors, bytes, controller.transfer_bytes / bytes, !(p[99] & 1), true};
    for (unsigned i = 0; i < 16; ++i)
        next.nguid[i] = p[104 + i];
    for (unsigned i = 0; i < 8; ++i)
        next.eui64[i] = p[120 + i];
    out = next;
    return true;
}

bool namespace_list(const uint8_t* p, size_t size, uint32_t after, uint32_t* ids, size_t capacity,
                    size_t& count) {
    if (!p || size != page_bytes || !ids || capacity > namespace_ids_per_page || after == UINT32_MAX)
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

bool prps(const uint64_t* pages, size_t count, uint32_t bytes, uint64_t list_iova, Prps& out) {
    if (!pages || !bytes || bytes > max_transfer || count != (bytes + page_bytes - 1) / page_bytes)
        return false;
    for (size_t i = 0; i < count; ++i) {
        if (!page(pages[i]))
            return false;
        for (size_t j = 0; j < i; ++j)
            if (pages[i] == pages[j])
                return false;
        if (count > 2 && pages[i] == list_iova)
            return false;
    }
    Prps next;
    next.first = pages[0];
    if (count == 2)
        next.second = pages[1];
    if (count > 2) {
        if (!page(list_iova))
            return false;
        next.second = list_iova;
        for (size_t i = 1; i < count; ++i)
            next.list[i - 1] = pages[i];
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
        next.words[12] = request.sectors - 1;
    }
    out = next;
    return true;
}
}

namespace kernel::nvme {
bool QueueState::initialize(unsigned depth, uint16_t qid) {
    if (depth_ || depth < 2 || depth > max_queue_depth)
        return false;
    depth_ = depth;
    qid_ = qid;
    return true;
}

bool QueueState::reserve(uint16_t cid, uint16_t& at) {
    if (!depth_ || failed_ || cid >= depth_ || live_[cid] || (tail_ + 1) % depth_ == sq_head_)
        return false;
    at = tail_;
    slot_cid_[tail_] = cid;
    consumed_[cid] = false;
    tail_ = (tail_ + 1) % depth_;
    live_[cid] = true;
    ++outstanding_;
    return true;
}

bool QueueState::complete(const Completion& entry) {
    // A phase mismatch is simply an unproduced entry, not corruption.
    if (!depth_ || failed_ || bool(entry.status & 1) != phase_)
        return false;
    if (entry.reserved || entry.sq_id != qid_ || entry.sq_head >= depth_ || entry.cid >= depth_ ||
        !live_[entry.cid] ||
        (entry.sq_head + depth_ - sq_head_) % depth_ > (tail_ + depth_ - sq_head_) % depth_) {
        failed_ = true;
        return false;
    }
    bool consumed = consumed_[entry.cid];
    for (unsigned at = sq_head_; at != entry.sq_head; at = (at + 1) % depth_)
        consumed |= slot_cid_[at] == entry.cid;
    if (!consumed) {
        failed_ = true;
        return false;
    }
    for (unsigned at = sq_head_; at != entry.sq_head; at = (at + 1) % depth_)
        consumed_[slot_cid_[at]] = true;
    sq_head_ = entry.sq_head;
    live_[entry.cid] = false;
    --outstanding_;
    if (++cq_head_ == depth_) {
        cq_head_ = 0;
        phase_ = !phase_;
    }
    return true;
}
}
