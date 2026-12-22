// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/ext2_mutation.hpp>

namespace kernel::ext2 {
using namespace htree;

long Mutator::mount_state(bool clean) {
    if (volume_.format_ == Format::ext2) {
        const uint8_t state[2] = {uint8_t(clean), 0};
        if (auto e = writer_.write(writer_.context, 1024 + 58, state, sizeof(state)))
            return e;
    } else {
        uint8_t super[1024];
        if (!writer_.reader.read(writer_.reader.context, 1024, super, sizeof(super)))
            return -TU_EIO;
        // e2fsck uses s_mnt_count for tune2fs -c. Read-only probes and
        // private journal previews never pass through this writer path.
        if (!clean) {
            if (u16(super + 52) != UINT16_MAX)
                p16(super + 52, u16(super + 52) + 1);
            // Refresh stale aggregate counters in the existing mount write.
            // Further edits maintain both levels in the same transaction.
            const auto free = volume_.initial_free();
            p32(super + 12, free.blocks);
            if (volume_.incompat_ & ext4::wide)
                p32(super + 344, free.blocks >> 32);
            p32(super + 16, free.inodes);
        }
        if (wall_seconds_) {
            const auto seconds = wall_seconds_();
            // ext4 superblock timestamps are unsigned 40-bit seconds.
            if (seconds >= (uint64_t(1) << 40))
                return -TU_EOVERFLOW;
            if (!clean) {
                p32(super + 44, seconds);
                super[0x275] = seconds >> 32;
            }
            p32(super + 48, seconds);
            super[0x274] = seconds >> 32;
        }
        if (volume_.journaled()) {
            p32(super + 96, volume_.incompat_ | (clean ? 0 : ext4::recover));
            if (volume_.orphan_inode_)
                p32(super + 100, volume_.readonly_ | (clean ? 0 : ext4::orphan_present));
        } else
            p16(super + 58, clean ? 1 : 0);
        if (volume_.checksums_.enabled)
            p32(super + 1020, ext4::crc(~0u, super, 1020));
        if (auto e = writer_.write(writer_.context, 1024, super, sizeof(super)))
            return e;
    }
    return writer_.sync(writer_.context);
}

// Uninitialized bitmaps contain arbitrary old media. Linux ext4 reconstructs
// them from the system zones, reserving padding through the end of the block.
// Publish the bitmap, cleared flag and new descriptor checksum in the same edit.
long Mutator::prepare_bitmap(uint32_t group, bool inode, uint8_t*& bits) {
    const auto& g = volume_.groups_[group];
    const auto size = volume_.block_bytes_;
    // Use the private edit image as the allocation map. The group lease
    // protects it from preparation through publication. No stack-sized
    // copy or read-modify-read is needed for a single run of bits.
    const auto block = inode ? g.inode_bitmap : g.block_bitmap;
    const auto mask = inode ? ext4::inode_uninit : ext4::block_uninit;
    if (g.initial_flags & mask) {
        const auto where = volume_.descriptor_offset(group) + 18;
        uint8_t flags;
        if (auto e = read(where, &flags, 1))
            return e;
        if (flags & mask) {
            const auto per = inode ? volume_.inodes_per_group_ : volume_.per_group_;
            const auto start = uint64_t(group) * per + (inode ? 0 : volume_.first_);
            const auto available = (inode ? volume_.inodes_ : volume_.blocks_) - start;
            const auto end = start + (available < per ? available : per);
            if (auto e = stage(block, bits, true, false, true))
                return e;
            __builtin_memset(bits, 0, size);
            if (!inode) {
                auto& zones = volume_.work_->zones;
                for (auto* z = zones.lower(start); z != zones.end() && z->start < end; ++z) {
                    const auto limit = uint64_t(z->start) + z->count;
                    for (auto b = start > z->start ? start : z->start; b < end && b < limit; ++b)
                        bits[(b - start) / 8] |= 1u << ((b - start) % 8);
                }
                const auto resize = volume_.resize_indirect_;
                if (resize && resize >= start && resize < end)
                    bits[(resize - start) / 8] |= 1u << ((resize - start) % 8);
            }
            const unsigned used = end - start;
            __builtin_memset(bits + (used + 7) / 8, 0xff, size - (used + 7) / 8);
            if (used % 8)
                bits[used / 8] |= 0xffu << (used % 8);
            flags &= ~mask;
            if (auto e = patch(where, &flags, 1))
                return e;
            return 0;
        }
    }
    if (auto e = stage(block, bits, true))
        return e;
    return volume_.verify_bitmap(group, inode, bits);
}

// Seal only changed group records. Other records packed into this page can
// belong to concurrent writers and must retain their current bytes.
long Mutator::seal_metadata() {
    const auto size = volume_.block_bytes_;
    const auto& sums = volume_.checksums_;
    for (unsigned i = 0; i < work_->used; ++i) {
        auto& page = work_->pages[i];
        if (!page.dirty)
            continue;
        if (sums.enabled && page.block == volume_.first_) {
            auto* super = page.data + 1024 % size;
            p32(super + 1020, ext4::crc(~0u, super, 1020));
            continue;
        }
        const auto* z = volume_.work_->zones.find(page.block);
        if (!z || (z->kind != ext4::Kind::blocks && z->kind != ext4::Kind::inodes))
            continue;
        const auto where = volume_.descriptor_offset(z->owner);
        const auto slot = staged(where / size);
        if (slot < 0 || !work_->pages[slot].dirty)
            return -TU_EIO;
        auto* descriptor = work_->pages[slot].data + where % size;
        if (sums.legacy) {
            p16(descriptor + 30, sums.descriptor(z->owner, descriptor));
            continue;
        }
        const bool inode = z->kind == ext4::Kind::inodes;
        const auto length = (inode ? volume_.inodes_per_group_ : volume_.per_group_) / 8;
        const auto sum = ext4::crc(sums.seed, page.data, length);
        p16(descriptor + (inode ? 26 : 24), sum);
        if (sums.descriptor_bytes == 64)
            p16(descriptor + (inode ? 58 : 56), sum >> 16);
        p16(descriptor + 30, sums.descriptor(z->owner, descriptor));
    }
    return 0;
}

long Mutator::directory_patch(const Inode& directory, uint64_t block, unsigned base,
                              unsigned offset, const void* input, unsigned bytes) {
    const auto size = volume_.block_bytes_;
    if (!block || offset > size || bytes > size - offset)
        return -TU_EIO;
    if (auto e = patch(uint64_t(block) * size + offset, input, bytes))
        return e;
    const auto& sums = volume_.checksums_;
    if (!sums.enabled)
        return 0;
    auto* data = work_->pages[staged(block)].data;
    if (base)
        p32(data + size - ext4::index_tail, 0);
    else {
        p32(data + size - ext4::leaf_tail, 0);
        p32(data + size - 8, 0xde00000c);
    }
    uint32_t sum;
    if (!sums.directory(sums.inode_seed(directory.number, directory.generation), data, size, base,
                        sum))
        return -TU_EIO;
    p32(data + size - 4, sum);
    return 0;
}
}

namespace kernel::ext2 {
// Linux fs/ext4/orphan.c gives each unlinked or truncating inode a slot.
// Keep its index in the live inode so out-of-order last closes cost one
// staged block each. The allocation hint changes only after publication.
// A full orphan file can coexist with the legacy list on the same volume.
long Mutator::orphan(Inode& node, bool add) {
    if (!volume_.journaled())
        return 0;
    if (parent_ || orphan_delta_ || (add ? node.orphan_slot != UINT64_MAX : !orphans_))
        return -TU_EIO;
    orphan_delta_ = add ? 1 : -1;
    auto& file = volume_.work_->orphans;
    if (add ? file.available == UINT32_MAX : node.orphan_slot == UINT64_MAX)
        return orphan_chain(node.number, add);

    if (!file.entries)
        return -TU_EIO;
    const auto index = add ? file.available : node.orphan_slot / file.entries;
    if (index >= file.count)
        return -TU_EIO;
    const auto& block = file.blocks[index];
    uint8_t* data;
    if (auto e = stage(block.physical, data, true))
        return e;
    const auto bytes = volume_.block_bytes_;
    if (u32(data + bytes - ext4::orphan_tail) != ext4::orphan_magic ||
        (volume_.checksums_.enabled &&
         file.checksum(block.physical, data) != u32(data + bytes - 4)))
        return -TU_EIO;

    unsigned pos;
    if (add) {
        if (!block.free)
            return -TU_EIO;
        pos = block.hint;
        while (u32(data + pos * 4)) {
            pos = (pos + 1) % file.entries;
            if (pos == block.hint)
                return -TU_EIO;
        }
        node.orphan_slot = index * file.entries + pos;
        orphan_slot_ = node.orphan_slot;
    } else {
        pos = node.orphan_slot % file.entries;
        if (block.free >= file.entries || u32(data + pos * 4) != node.number)
            return -TU_EIO;
        orphan_slot_ = node.orphan_slot;
        node.orphan_slot = UINT64_MAX;
    }
    p32(data + pos * 4, add ? node.number : 0);
    if (volume_.checksums_.enabled)
        p32(data + bytes - 4, file.checksum(block.physical, data));
    return 0;
}

// i_dtime holds the next inode until the last live file retires. Never
// trust a stale cached next pointer: an unrelated close may have spliced
// a later element out of the list.
long Mutator::orphan_chain(uint32_t number, bool add) {
    uint8_t head[4];
    auto* raw = work_->publish_buffer;
    if (auto e = read(1024 + 232, head, 4))
        return e;
    size_t bytes;
    uint64_t offset;
    if (auto e = volume_.inode_storage(number, offset, bytes))
        return e;
    if (add) {
        if (auto e = patch(offset + 20, head, 4))
            return e;
        htree::p32(head, number);
        return patch(1024 + 232, head, 4); // store() subsequently seals this inode.
    }
    uint8_t successor[4];
    if (auto e = read(offset + 20, successor, 4))
        return e;
    auto current = htree::u32(head);
    if (current == number)
        return patch(1024 + 232, successor, 4);
    for (unsigned seen = 0; current && seen < volume_.inodes_; ++seen) {
        if (!volume_.ordinary_inode(current) || volume_.inode_storage(current, offset, bytes) ||
            read(offset, raw, bytes) || htree::u16(raw + 26) ||
            !volume_.checksums_.check_inode(current, raw, bytes))
            return -TU_EIO;
        if (htree::u32(raw + 20) == number) {
            __builtin_memcpy(raw + 20, successor, 4);
            volume_.checksums_.seal_inode(current, raw, bytes);
            return patch(offset, raw, bytes);
        }
        current = htree::u32(raw + 20);
    }
    return -TU_EIO;
}
}

namespace kernel::ext2 {
long Mutator::read_live(uint64_t offset, void* output, size_t count) const {
    const auto& source = writer_.reader;
    // A concurrent session's transport takes the domain and calls the mount
    // owner's read_live. Never inspect the parent's hash without that lease.
    if (!journal_.active() || !journal_.pending())
        return source.read(source.context, offset, output, count) ? 0 : -TU_EIO;
    const auto size = volume_.block_bytes_;
    auto* p = static_cast<uint8_t*>(output);
    while (count) {
        const auto within = offset % size;
        const auto n = count < size - within ? count : size - within;
        if (auto* data = journal_.image(offset / size))
            __builtin_memcpy(p, data + within, n);
        else if (!source.read(source.context, offset, p, n))
            return -TU_EIO;
        offset += n;
        p += n;
        count -= n;
    }
    return 0;
}

// The lease covers a group or inode, not every record sharing its disk
// block. Merge only our changes into the latest after-image while publishing.
long Mutator::rebase_metadata() {
    const auto size = volume_.block_bytes_;
    if (block_delta_ || inode_delta_) {
        uint8_t* page;
        if (auto e = stage(volume_.first_, page, true, false, true))
            return e;
        if (auto e = parent_->read_live(uint64_t(volume_.first_) * size, page, size))
            return e;
        auto* s = page + 1024 % size;
        const bool wide = volume_.blocks_ > UINT32_MAX;
        const auto floor = ext4::combine(u32(s + 8), wide ? u32(s + 340) : 0);
        const int64_t blocks =
            int64_t(ext4::combine(u32(s + 12), wide ? u32(s + 344) : 0)) + block_delta_;
        const int64_t inodes = int64_t(u32(s + 16)) + inode_delta_;
        if (blocks < 0 || inodes < 0 ||
            (block_delta_ < 0 && !reserved_allocation_ && uint64_t(blocks) < floor))
            return -TU_ENOSPC;
        if (uint64_t(blocks) > volume_.blocks_ || inodes > volume_.inodes_)
            return -TU_EIO;
        p32(s + 12, blocks);
        if (wide)
            p32(s + 344, uint64_t(blocks) >> 32);
        p32(s + 16, inodes);
    }
    // Group leases preserve our records. If nobody published since the
    // first sample, the untouched neighbours are still current too. Check
    // under the same exclusive gate as publication, after merging counts.
    if (sampled_epoch_ == dirty_epoch())
        return 0;
    for (unsigned i = 0; i < work_->used; ++i) {
        auto& p = work_->pages[i];
        if (!p.dirty || p.fresh)
            continue;
        auto stride = shared_record(p.block);
        if (!stride)
            continue;
        auto* live = work_->publish_buffer;
        if (auto e = parent_->read_live(uint64_t(p.block) * size, live, size))
            return e;
        // Preserve untouched runs with bulk copies. The lease is held from
        // the first patch through this merge and the journal publication.
        unsigned begin = 0;
        for (unsigned at = 0; at < size; at += stride) {
            if (!p.owns(at / stride))
                continue;
            if (at != begin)
                __builtin_memcpy(p.data + begin, live + begin, at - begin);
            begin = at + stride;
        }
        if (begin != size)
            __builtin_memcpy(p.data + begin, live + begin, size - begin);
    }
    return 0;
}

// Fast-commit records describe file state, not tree operations. Include a
// contiguous new extent when needed. Namespace edits, frees, unwritten
// conversions with complex layouts and fragmented allocations use full JBD2.
ext4::Journal::FileEdit Mutator::file_change(const Inode* file) const {
    uint64_t offset;
    size_t length;
    if (!file || !file->links || !(file->flags & ext4::extent_inode) || file->xattr ||
        work_->retired_count || volume_.inode_storage(file->number, offset, length))
        return {};
    const auto size = volume_.block_bytes_;
    const auto slot = staged(offset / size);
    if (slot < 0 || !work_->pages[slot].dirty)
        return {};
    return {file->number, work_->pages[slot].data + offset % size, unsigned(length)};
}

long Mutator::journal_commit(bool synchronous, const Inode* file) {
    auto& mount = parent_ ? *parent_ : *this;
    auto& log = mount.journal_;
    const auto size = volume_.block_bytes_;
    if (parent_)
        concurrent_.lock_domain(concurrent_.context);

    struct Gate {
        Concurrency& ops;

        ~Gate() {
            if (ops.unlock_domain)
                ops.unlock_domain(ops.context);
        }
    } gate{concurrent_};

    if (auto e = failure())
        return e;
    if (parent_)
        if (auto e = rebase_metadata())
            return e;
    if (volume_.checksums_.groups())
        if (auto e = seal_metadata())
            return e;
    if (!log.active()) {
        // Extent volumes without a journal still need atomic publication
        // of rebased checksums. The unclean marker protects offline recovery.
        auto& io = mount.writer_;
        if (io.begin_edit)
            if (auto e = io.begin_edit(io.context, work_->used))
                return e;
        long error = work_->replacement_count ? writer_.publish_pages(writer_.context) : 0;
        for (unsigned i = 0; !error && i < work_->used; ++i) {
            const auto& page = work_->pages[i];
            if (page.dirty && !(work_->replacement_count && page.logical != UINT64_MAX))
                error = io.write(io.context, uint64_t(page.block) * size, page.data, size);
        }
        if (io.end_edit)
            io.end_edit(io.context);
        if (error)
            return fail(error);
        publish_placement();
        mark_pending();
        if (synchronous)
            if (auto e = io.sync(io.context))
                return fail(e);
        return failure();
    }
    const bool log_data = log.journals_data() || work_->log_data;
    // Derive the fast record while counting credits, before any I/O. An
    // unsupported allocation (e.g. an external tree) should share the last
    // full transaction's checkpoint instead of forcing it at each fsync.
    auto edit = log.fast_enabled() && !log_data ? file_change(file) : ext4::Journal::FileEdit{};
    unsigned credits = 0;
    bool reuse = false;
    for (unsigned i = 0; i < work_->used; ++i) {
        const auto& page = work_->pages[i];
        if (!page.dirty)
            continue;
        if (page.logical == UINT64_MAX || log_data)
            ++credits;
        if (!page.fresh)
            continue;
        if (edit.raw)
            edit.extend(page.logical, page.block);
        if (page.logical != UINT64_MAX) {
            const auto relative = page.block - volume_.first_;
            auto& group = volume_.groups_[relative / volume_.per_group_];
            reuse |= log.reused(group.block_bitmap, relative % volume_.per_group_, page.block);
        }
    }
    const bool candidate = edit.replay_bytes() != 0;
    if (reuse)
        if (auto e = log.commit())
            return fail(e);
    auto& io = mount.writer_;
    for (;;) {
        if (auto e = log.reserve(credits, candidate))
            return log.failure() ? fail(e) : e;
        if (!io.begin_edit)
            break;
        if (auto e = io.begin_edit(io.context, work_->replacement_count))
            return e;
        // Dirty-pressure assistance during admission may itself journal
        // earlier data pages. Recheck our prepaid credits before publishing.
        if (log.ready(credits))
            break;
        io.end_edit(io.context);
    }
    long error = work_->replacement_count ? writer_.publish_pages(writer_.context) : 0;
    uint64_t published = 0;
    for (unsigned i = 0; !error && i < work_->used; ++i) {
        const auto& page = work_->pages[i];
        if (!page.dirty)
            continue;
        const bool data = page.logical != UINT64_MAX;
        if (!data || log_data)
            log.put(page.block, page.bytes(), data);
        else if (!work_->replacement_count)
            error = io.write(io.context, uint64_t(page.block) * size, page.data, size);
        ++published;
    }
    __atomic_add_fetch(&counters().committed_pages, published, __ATOMIC_RELAXED);
    if (io.end_edit)
        io.end_edit(io.context);
    if (error)
        return fail(error);
    log.track(edit);
    bool checkpoint = false;
    for (unsigned i = 0; i < work_->retired_count; ++i) {
        auto run = work_->retired[i];
        while (run.count) {
            const auto relative = run.first - volume_.first_;
            const auto bit = relative % volume_.per_group_;
            const auto span = volume_.per_group_ - bit;
            const auto n = run.count < span ? run.count : span;
            const auto& group = volume_.groups_[relative / volume_.per_group_];
            checkpoint |= !log.retire(group.block_bitmap, bit, n);
            run.first += n;
            run.count -= n;
        }
    }
    publish_placement();
    mark_pending();
    if (synchronous || checkpoint) {
        // Do not recurse into the dirty data queue while a data=journal
        // publication still holds its replacement pins. Its bytes are in JBD2.
        if (auto e = synchronous && !checkpoint && !log_data ? log.sync() : log.commit(!checkpoint))
            return fail(e);
        __atomic_add_fetch(&counters().fences, uint64_t(1), __ATOMIC_RELAXED);
    }
    return failure();
}

// page_mkwrite and buffered writes can both reuse a resident mapping.
// Requiring an existing after-image keeps this path nonblocking under
// the cache contents lock. A new transaction uses ordinary preparation.
long Mutator::overwrite(Inode& file, Timestamp now) {
    if (auto e = failure())
        return e;
    if (!journal_.active() || active_ || !writer_.defer_metadata || !file.links ||
        file.file_capability || (file.mode & (TU_S_IFMT | 06000u)) != TU_S_IFREG ||
        (file.flags & ~(Inode::advisory_flags | TU_FS_SYNC_FL)) != ext4::extent_inode)
        return -TU_EAGAIN;
    size_t bytes;
    uint64_t offset;
    if (auto e = volume_.inode_storage(file.number, offset, bytes))
        return e;
    const auto block = offset / volume_.block_bytes_;
    const auto within = unsigned(offset % volume_.block_bytes_);
    const auto* image = journal_.image(block);
    if (!image)
        return -TU_EAGAIN;
    auto* record = work_->publish_buffer;
    __builtin_memcpy(record, image + within, bytes);
    auto ctime = now;
    if (auto e = ctime.store(Format::ext4, record, bytes, 12, 132))
        return e;
    if (auto e = now.store(Format::ext4, record, bytes, 16, 136))
        return e;
    volume_.checksums_.seal_inode(file.number, record, bytes);
    if (!journal_.replace_inode(block, within, file.number, record, bytes))
        return -TU_EAGAIN;
    file.ctime = ctime;
    file.mtime = now;
    mark_pending();
    return 0;
}

long Mutator::checkpoint(bool data_batch) {
    if (auto e = failure())
        return e;
    if (!mounted_ || parent_ || !journal_.active())
        return -TU_EINVAL;
    // Resident overwrites and writable mappings can be newer than the
    // captured data image. A timed commit collects them first. Its writeback
    // callbacks enter with data_batch set and must never recurse here.
    if (!data_batch && journal_.pending_data())
        if (auto e = writer_.sync(writer_.context))
            return fail(e);
    if (auto e = journal_.commit(data_batch))
        return fail(e);
    return 0;
}

long Mutator::journal_data(uint64_t offset, const void* data, size_t length, size_t valid) {
    if (auto e = failure())
        return e;
    const auto size = volume_.block_bytes_;
    if (!journal_.active() || !data || valid > length || offset % size || length % size ||
        offset >= volume_.bytes_ || length > volume_.bytes_ - offset)
        return -TU_EIO;
    auto* p = static_cast<const uint8_t*>(data);
    while (length) {
        if (auto e = journal_.reserve(1))
            return fail(e);
        const auto payload = valid < size ? valid : size;
        journal_.put(offset / size, p, true, payload);
        valid -= payload;
        offset += size;
        p += size;
        length -= size;
    }
    return 0;
}
}
