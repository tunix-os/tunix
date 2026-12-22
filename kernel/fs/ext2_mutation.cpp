// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#if !__STDC_HOSTED__
#include <kernel/storage_profile.hpp>
#include <kernel/tuning.hpp>
#endif
#include <kernel/ext2_mutation.hpp>
#include <kernel/ext_bitmap.hpp>

namespace kernel::ext2 {
namespace {
uint16_t u16(const uint8_t* p) {
    return uint16_t(p[0]) | uint16_t(p[1]) << 8;
}

uint32_t u32(const uint8_t* p) {
    return u16(p) | uint32_t(u16(p + 2)) << 16;
}

void p16(uint8_t* p, uint16_t value) {
    p[0] = value;
    p[1] = value >> 8;
}

void p32(uint8_t* p, uint32_t value) {
    p16(p, value);
    p16(p + 2, value >> 16);
}

bool adjusted(uint32_t value, int delta, uint32_t maximum, uint32_t& result) {
    const int64_t sum = int64_t(value) + delta;
    if (sum < 0 || uint64_t(sum) > maximum)
        return false;
    result = uint32_t(sum);
    return true;
}
}

class Mutator::Edit {
public:
    explicit Edit(Mutator& m) : m_(m) {
        // Private proofs prevent validation of staged bytes from escaping this
        // edit, including preparation failure and rollback of unpublished data.
        m_.volume_.staged_indexes_ = &m_.work_->validated;
        // Borrowed scratch may contain another edit's proofs. Clear once here;
        // later mutations need another clear only after a new proof is published.
        m_.volume_.staged_indexes_live_ = true;
        m_.volume_.invalidate_indexes();
        m_.volume_.metadata_context_ = &m_;
        m_.volume_.metadata_ = [](void* p, uint64_t block, const uint8_t*& out) -> long {
            auto& self = *static_cast<Mutator*>(p);
            for (const auto& ref : self.work_->metadata)
                if (ref.block == block) {
                    out = ref.bytes;
                    return 0;
                }
            uint8_t* data;
            const auto error = self.stage(block, data);
            if (!error) {
                out = data;
                self.work_->metadata[self.work_->metadata_next++ % 4] = {block, data};
            }
            return error;
        };
        if (m_.parent_)
            m_.sampled_epoch_ = m_.dirty_epoch();
        m_.active_ = true;
        m_.work_->used = 0;
        m_.work_->replacement_count = 0;
        m_.work_->replacement_prepared = false;
        m_.work_->log_data = false;
        for (auto& ref : m_.work_->metadata)
            ref = {};
        m_.work_->metadata_next = 0;
        for (auto& slot : m_.work_->page_index)
            slot = 0;
        m_.work_->retired_count = m_.work_->retired_blocks = 0;
        m_.work_->changed_count = 0;
        m_.block_delta_ = m_.inode_delta_ = 0;
        m_.reserved_allocation_ = false;
        m_.orphan_delta_ = 0;
        m_.orphan_slot_ = UINT64_MAX;
    }

    ~Edit() {
        if (m_.work_->replacement_prepared)
            m_.writer_.finish_pages(m_.writer_.context);
        m_.work_->replacement_prepared = false;
        m_.work_->replacement_count = 0;
        m_.volume_.metadata_ = nullptr;
        m_.volume_.metadata_context_ = nullptr;
        m_.volume_.staged_indexes_ = nullptr; // Discard private proofs with the edit.
        m_.active_ = false;
        m_.work_->used = 0;
        for (auto& ref : m_.work_->metadata)
            ref = {};
        m_.work_->metadata_next = 0;
        m_.work_->retired_count = m_.work_->retired_blocks = 0;
    }

private:
    Mutator& m_;
};

long Mutator::failure() const {
    return __atomic_load_n(&(parent_ ? parent_ : this)->failure_, __ATOMIC_ACQUIRE);
}

Mutator::Diagnostics& Mutator::counters() {
    return (parent_ ? parent_ : this)->diagnostics_;
}

uint64_t Mutator::dirty_epoch() const {
    return __atomic_load_n(&(parent_ ? parent_ : this)->dirty_epoch_, __ATOMIC_ACQUIRE);
}

bool Mutator::pending() const {
    return dirty_epoch() !=
           __atomic_load_n(&(parent_ ? parent_ : this)->clean_epoch_, __ATOMIC_ACQUIRE);
}

void Mutator::mark_pending() {
    auto& epoch = (parent_ ? parent_ : this)->dirty_epoch_;
    auto value = __atomic_load_n(&epoch, __ATOMIC_RELAXED);
    for (;;) {
        if (value == UINT64_MAX) {
            (void)fail(-TU_EOVERFLOW);
            return;
        }
        if (__atomic_compare_exchange_n(&epoch, &value, value + 1, false, __ATOMIC_RELEASE,
                                        __ATOMIC_RELAXED))
            return;
    }
}

void Mutator::cleaned(uint64_t through) {
    auto& epoch = (parent_ ? parent_ : this)->clean_epoch_;
    auto value = __atomic_load_n(&epoch, __ATOMIC_RELAXED);
    while (value < through && !__atomic_compare_exchange_n(&epoch, &value, through, false,
                                                           __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {
    }
}

long Mutator::fail(long error) {
    auto& status = (parent_ ? parent_ : this)->failure_;
    long expected = 0;
    const auto code = error < 0 ? error : -TU_EIO;
    if (__atomic_compare_exchange_n(&status, &expected, code, false, __ATOMIC_ACQ_REL,
                                    __ATOMIC_ACQUIRE)) {
#if !__STDC_HOSTED__
        if ((parent_ ? parent_ : this)->journal_.active())
            tuning::ext4_abort();
#endif
        writer_.poison(writer_.context, code);
    }
    return failure();
}

long Mutator::session(Mutator& destination, Writer writer, MutationWorkspace& scratch,
                      Concurrency concurrency) {
    if (!mounted_ || active_ || parent_ || destination.mounted_ || destination.work_ || failure() ||
        !concurrency.group || !concurrency.reserve_counts || !concurrency.publish_counts ||
        (volume_.format_ == Format::ext4 &&
         (!concurrency.lock_domain || !concurrency.unlock_domain)) ||
        !writer.write || !writer.sync || !writer.poison ||
        bool(writer.begin_edit) != bool(writer.end_edit))
        return -TU_EINVAL;
    destination.parent_ = this;
    destination.concurrent_ = concurrency;
    destination.volume_ = volume_;
    destination.writer_ = writer;
    destination.work_ = &scratch;
    destination.mounted_ = true;
    destination.volume_.reader_ = {&destination, writer.reader.sectors, writer.reader.sector_bytes,
                                   [](void* context, uint64_t offset, void* output, size_t bytes) {
                                       auto& self = *static_cast<Mutator*>(context);
                                       return !self.failure() && !self.read(offset, output, bytes);
                                   }};
    return 0;
}

unsigned Mutator::shared_record(uint64_t block) const {
    if (volume_.descriptor_group(block) != UINT32_MAX)
        return volume_.checksums_.descriptor_bytes;
    if (volume_.format_ == Format::ext4) {
        const auto* z = volume_.work_->zones.find(block);
        return z && z->kind == ext4::Kind::table ? volume_.inode_bytes_ : 0;
    }
    if (block < volume_.first_ || block >= volume_.blocks_)
        return 0;
    const auto group = (block - volume_.first_) / volume_.per_group_;
    const auto table = volume_.groups_[group].table;
    return block >= table && block - table < volume_.table_blocks_ ? volume_.inode_bytes_ : 0;
}

long Mutator::admission(uint64_t offset, size_t bytes) const {
    if (offset > volume_.bytes_ || bytes > volume_.bytes_ - offset)
        return -TU_EIO;
    if (!concurrent_.group || !bytes)
        return 0;
    // Primary superblock and packed group descriptors have special publication:
    // counters are merged; descriptor edits publish changed bytes under their
    // owning group's lease, not a lock on group zero containing the table.
    const auto size = volume_.block_bytes_;
    const auto stride = volume_.checksums_.descriptor_bytes;
    const auto first = offset / size;
    const auto last = (offset + bytes - 1) / size;
    for (auto block = first; block <= last; ++block) {
        if (block <= volume_.first_)
            continue;
        const auto base = volume_.descriptor_group(block);
        if (base != UINT32_MAX) {
            const auto begin = base + (block == first ? (offset % size) / stride : 0);
            const auto end =
                uint64_t(base) +
                (block == last ? ((offset + bytes - 1) % size) / stride + 1 : size / stride);
            for (auto group = begin; group < end && group < volume_.group_count_; ++group) {
                if (auto error = concurrent_.group(concurrent_.context, group))
                    return error;
                if (!active_)
                    continue;
                // A neighbouring descriptor may have staged the block before this
                // lease was acquired. Rebase this record before applying our delta.
                const auto record = volume_.descriptor_offset(group);
                const auto index = staged(record / volume_.block_bytes_);
                if (index >= 0) {
                    auto& page = work_->pages[index];
                    const auto within = record % volume_.block_bytes_;
                    const auto local = within / stride;
                    auto& seen = page.descriptor_seen[local / 64];
                    const auto bit = uint64_t(1) << (local % 64);
                    if (seen & bit)
                        continue;
                    if (read_live(record, page.data + within, stride))
                        return -TU_EIO;
                    seen |= bit;
                }
            }
            continue;
        }
        // The caller holds the inode lease before touching its table record.
        // Different inode records in this block publish independently.
        if (shared_record(block))
            continue;
        auto group = unsigned((block - volume_.first_) / volume_.per_group_);
        // A flex group's bitmap is protected by its logical group lease.
        if (volume_.format_ == Format::ext4) {
            const auto* z = volume_.work_->zones.find(block);
            if (z && (z->kind == ext4::Kind::blocks || z->kind == ext4::Kind::inodes))
                group = z->owner;
        }
        if (auto error = concurrent_.group(concurrent_.context, group))
            return error;
    }
    return 0;
}

long Mutator::read(uint64_t offset, void* output, size_t count) const {
    if (auto error = admission(offset, count))
        return error;
    if (!active_)
        return read_live(offset, output, count);
    auto* out = static_cast<uint8_t*>(output);
    const auto block_bytes = volume_.block_bytes_;
    while (count) {
        const auto within = offset % block_bytes;
        const auto amount = count < block_bytes - within ? count : block_bytes - within;
        const uint8_t* staged = nullptr;
        const auto index = this->staged(offset / block_bytes);
        if (index >= 0)
            staged = work_->pages[index].bytes();
        if (staged) {
            __builtin_memcpy(out, staged + within, amount);
        } else if (read_live(offset, out, amount))
            return -TU_EIO;
        offset += amount;
        out += amount;
        count -= amount;
    }
    return 0;
}

int Mutator::staged(uint64_t block) const {
    unsigned slot = (block * 2654435761u) & MutationWorkspace::index_mask;
    while (const auto entry = work_->page_index[slot]) {
        if (work_->pages[entry - 1].block == block)
            return entry - 1;
        slot = (slot + 1) & MutationWorkspace::index_mask;
    }
    return -1;
}

long Mutator::stage(uint64_t block, uint8_t*& output, bool dirty, bool initialize, bool replace) {
#if !__STDC_HOSTED__
    storage_profile::Scope profile(storage_profile::Phase::ext2_stage);
#endif
    if (dirty)
        volume_.invalidate_indexes();
    if (!active_ || block >= volume_.blocks_)
        return -TU_EIO;
    const auto index = staged(block);
    if (index >= 0) {
        auto& page = work_->pages[index];
        page.dirty |= dirty;
        if (page.borrowed) {
            __builtin_memcpy(page.data, page.borrowed, volume_.block_bytes_);
            page.borrowed = nullptr;
        }
        output = page.data;
        return 0;
    }
    if (work_->used == MutationWorkspace::capacity)
        return -TU_E2BIG;
    auto& page = work_->pages[work_->used];
    if (volume_.descriptor_group(block) == UINT32_MAX)
        if (auto error = admission(uint64_t(block) * volume_.block_bytes_, volume_.block_bytes_))
            return error;
    if (replace && shared_record(block))
        return -TU_EIO; // Full data replacement must never bypass packed metadata preservation.
    page.data = work_->storage[work_->used];
    if (!initialize && !replace &&
        read_live(uint64_t(block) * volume_.block_bytes_, page.data, volume_.block_bytes_))
        return -TU_EIO;
    add_stage(block, dirty, initialize);
    output = page.data;
    return 0;
}

// Caller proved capacity and unique ownership. Only the edit index identifies
// initialized slots. Scratch storage is intentionally reused without a bulk zero.
MutationWorkspace::Page& Mutator::add_stage(uint64_t block, bool dirty, bool fresh) {
    auto& page = work_->pages[work_->used];
    page.data = work_->storage[work_->used];
    page.block = block;
    page.dirty = dirty;
    page.fresh = fresh;
    page.borrowed = nullptr;
    page.logical = UINT64_MAX;
    for (auto& word : page.descriptor_seen)
        word = 0;
    for (auto& word : page.edited)
        word = 0;
    unsigned slot = (block * 2654435761u) & MutationWorkspace::index_mask;
    while (work_->page_index[slot])
        slot = (slot + 1) & MutationWorkspace::index_mask;
    work_->page_index[slot] = ++work_->used;
    return page;
}

long Mutator::patch(uint64_t offset, const void* input, size_t count) {
    if (auto error = admission(offset, count))
        return error;
    if (offset > volume_.bytes_ || count > volume_.bytes_ - offset)
        return -TU_EIO;
    const auto* source = static_cast<const uint8_t*>(input);
    while (count) {
        uint8_t* data;
        const auto block = offset / volume_.block_bytes_;
        if (auto error = stage(block, data, true))
            return error;
        const auto within = offset % volume_.block_bytes_;
        const auto amount =
            count < volume_.block_bytes_ - within ? count : volume_.block_bytes_ - within;
        // All changes to packed metadata start here, after admission has
        // acquired the relevant leases. A subsequent read of another group
        // in the same block may sample its record but cannot publish it.
        if (const unsigned stride = concurrent_.group ? shared_record(block) : 0) {
            auto& page = work_->pages[staged(block)];
            for (auto record = within / stride; record <= (within + amount - 1) / stride;
                 ++record) {
                const auto mask = uint64_t(1) << (record % 64);
                page.edited[record / 64] |= mask;
                if (stride == volume_.checksums_.descriptor_bytes)
                    page.descriptor_seen[record / 64] |= mask;
            }
        }
        __builtin_memmove(data + within, source, amount);
        offset += amount;
        source += amount;
        count -= amount;
    }
    return 0;
}

long Mutator::prepare_file(const Inode& node, uint64_t boundary_page) {
#if !__STDC_HOSTED__
    storage_profile::Scope profile(storage_profile::Phase::ext2_file_prepare);
#endif
    work_->log_data = node.journal_data();
    if (!writer_.prepare_pages)
        return 0;
    if (!writer_.publish_pages || !writer_.finish_pages)
        return -TU_EINVAL;
    // Dirty data stages already carry allocation proofs under this edit's inode
    // and group leases. Reuse them instead of walking and validating their tree
    // again merely to change the cache ownership key.
    for (unsigned i = 0; i < work_->used; ++i) {
        const auto& block = work_->pages[i];
        if (!block.dirty || block.logical == UINT64_MAX)
            continue;
        const auto page = block.logical * volume_.block_bytes_ / 4096;
        unsigned slot = 0;
        while (slot < work_->replacement_count && work_->replacements[slot].page != page)
            ++slot;
        if (slot == work_->replacement_count) {
            if (slot == file_pages::WritePage::batch_pages)
                return -TU_E2BIG;
            work_->replacements[slot].page = page;
            for (auto& b : work_->replacement_blocks[slot])
                b = 0;
            ++work_->replacement_count;
        }
        work_->replacement_blocks[slot][block.logical % (4096 / volume_.block_bytes_)] =
            block.block;
    }
    if (boundary_page != UINT64_MAX) {
        // A sub-page block-aligned shrink can release ownership without
        // staging writes to a surviving sector. Still publish the new layout.
        unsigned slot = 0;
        while (slot < work_->replacement_count && work_->replacements[slot].page != boundary_page)
            ++slot;
        if (slot == work_->replacement_count) {
            if (slot == file_pages::WritePage::batch_pages)
                return -TU_E2BIG;
            work_->replacements[slot].page = boundary_page;
            for (auto& block : work_->replacement_blocks[slot])
                block = 0;
            ++work_->replacement_count;
        }
    }
    Volume::MappingScratch mapping;
    for (unsigned i = 0; i < work_->replacement_count; ++i) {
        auto& replacement = work_->replacements[i];
        const auto base = replacement.page * 4096;
        if (base >= node.size)
            return -TU_EIO;
        const auto left = node.size - base;
        replacement.valid = left < 4096 ? unsigned(left) : 4096;
        replacement.layout = {};
        replacement.captured = true;
        replacement.borrowed = nullptr;
        // No holes, tail or surviving slices to merge. The Edit owns the
        // immutable stage (or checked write buffer) through finish_pages.
        if (volume_.block_bytes_ == 4096 && replacement.valid == 4096 &&
            work_->replacement_blocks[i][0]) {
            const auto block = work_->replacement_blocks[i][0];
            const auto slot = staged(block);
            if (slot < 0 || work_->pages[slot].logical != replacement.page)
                return -TU_EIO;
            replacement.borrowed = work_->pages[slot].bytes();
            replacement.layout.extents[0] = {uint64_t(block) * 4096, 0, 4096};
            replacement.layout.count = 1;
            continue;
        }
        for (unsigned at = 0; at < 4096; at += volume_.block_bytes_) {
            uint64_t physical = work_->replacement_blocks[i][at / volume_.block_bytes_];
            if (!physical && at < replacement.valid) {
                if (auto error =
                        volume_.map(node, (base + at) / volume_.block_bytes_, physical, &mapping))
                    return error;
                if (physical)
                    replacement.captured = false; // Surviving slice outside this write.
            }
            if (!physical) {
                __builtin_memset(replacement.data + at, 0, volume_.block_bytes_);
                continue;
            }
            const uint64_t disk = uint64_t(physical) * volume_.block_bytes_;
            if (auto error = read(disk, replacement.data + at, volume_.block_bytes_))
                return error;
            auto& layout = replacement.layout;
            if (layout.count &&
                layout.extents[layout.count - 1].disk + layout.extents[layout.count - 1].bytes ==
                    disk &&
                layout.extents[layout.count - 1].offset + layout.extents[layout.count - 1].bytes ==
                    at)
                layout.extents[layout.count - 1].bytes += volume_.block_bytes_;
            else
                layout.extents[layout.count++] = {disk, at, volume_.block_bytes_};
        }
        for (unsigned at = replacement.valid; at < 4096; ++at)
            replacement.data[at] = 0;
    }
    if (!work_->replacement_count)
        return 0;
    work_->replacement_prepared = true;
    return writer_.prepare_pages(writer_.context, work_->replacements, work_->replacement_count);
}

long Mutator::commit(bool durable, bool synchronous, const Inode* file) {
#if !__STDC_HOSTED__
    storage_profile::Scope profile(storage_profile::Phase::ext2_commit);
#endif
    if (volume_.format_ == Format::ext4 && (parent_ || volume_.journaled())) {
        if (auto e = journal_commit(synchronous || !writer_.defer_metadata, file))
            return e;
        if (orphan_delta_) {
            if (orphan_slot_ != UINT64_MAX)
                volume_.work_->orphans.publish(orphan_slot_, orphan_delta_ > 0);
            orphans_ += orphan_delta_;
        }
        return 0;
    }
    const auto error = commit_home(durable, synchronous);
    if (!error)
        publish_placement();
    return error;
}

long Mutator::commit_home(bool durable, bool synchronous) {
    if (volume_.checksums_.groups())
        if (auto e = seal_metadata())
            return e;
    // Retire older overwrite data before publishing allocation, free-space,
    // permission or namespace changes that could expose/reuse those bytes.
    if (!writer_.defer_metadata && durable && pending()) {
        const auto through = dirty_epoch();
        if (auto error = writer_.sync(writer_.context))
            return fail(error);
        cleaned(through);
        __atomic_add_fetch(&counters().fences, uint64_t(1), __ATOMIC_RELAXED);
    }
    if (concurrent_.reserve_counts && (block_delta_ || inode_delta_))
        if (auto error = concurrent_.reserve_counts(concurrent_.context, block_delta_, inode_delta_,
                                                    reserved_allocation_))
            return error; // No byte has been published; discard this private edit.
    bool published_data = false;
    bool fresh = false;
    for (unsigned i = 0; i < work_->used; ++i)
        fresh |= work_->pages[i].dirty && work_->pages[i].fresh;
    // Legacy synchronous publication persists fresh blocks before their links.
    // Buffered mode publishes the entire prepared edit under one gate; explicit
    // synchronization owns persistence of its data and metadata dependencies.
    for (unsigned pass = fresh && !writer_.defer_metadata ? 0 : 1; pass < 2; ++pass) {
        if (writer_.begin_edit)
            if (auto error = writer_.begin_edit(writer_.context, work_->used))
                return fail(error); // This mutator cannot roll back its prepared in-memory state.

        struct Publication {
            partition::Writer& writer;
            bool held;

            void finish() {
                if (held) {
                    writer.end_edit(writer.context);
                    held = false;
                }
            }

            ~Publication() {
                finish();
            }
        } publication{writer_, writer_.begin_edit != nullptr};

        if (work_->replacement_count && !published_data) {
            if (auto error = writer_.publish_pages(writer_.context))
                return fail(error);
            published_data = true;
        }
        if (pass == 1 && concurrent_.publish_counts && (block_delta_ || inode_delta_))
            if (auto error = concurrent_.publish_counts(concurrent_.context))
                return fail(error);
        for (unsigned i = 0; i < work_->used; ++i) {
            const auto& page = work_->pages[i];
            if (page.dirty && !(work_->replacement_count && page.logical != UINT64_MAX) &&
                (writer_.defer_metadata || page.fresh == (pass == 0))) {
                __atomic_add_fetch(&counters().committed_pages, uint64_t(1), __ATOMIC_RELAXED);
                const auto record = shared_record(page.block);
                if (concurrent_.group && !page.fresh && record) {
                    // Packed descriptors and inode records have independent
                    // owners. Publish whole changed records, not stale neighbors.
                    for (unsigned at = 0; at < volume_.block_bytes_; at += record) {
                        if (page.owns(at / record))
                            if (auto error =
                                    writer_.write(writer_.context,
                                                  uint64_t(page.block) * volume_.block_bytes_ + at,
                                                  page.data + at, record))
                                return fail(error);
                    }
                } else {
                    // A 1/2-KiB block store alone would read the old 4-KiB cache
                    // page. Merge a fully staged physical page without crossing
                    // packed-record ownership or the synchronous pass boundary.
                    const unsigned count = 4096 / volume_.block_bytes_;
                    unsigned indices[4]{};
                    bool merge = count > 1 && !(uint64_t(page.block) * volume_.block_bytes_ % 4096);
                    for (unsigned n = 0; merge && n < count; ++n) {
                        const auto index = staged(page.block + n);
                        merge = index >= 0 && work_->pages[index].dirty &&
                                !(work_->replacement_count &&
                                  work_->pages[index].logical != UINT64_MAX) &&
                                !shared_record(page.block + n) &&
                                (writer_.defer_metadata || work_->pages[index].fresh == page.fresh);
                        if (merge)
                            indices[n] = unsigned(index);
                    }
                    if (merge) {
                        for (unsigned n = 0; n < count; ++n)
                            __builtin_memcpy(work_->publish_buffer + n * volume_.block_bytes_,
                                             work_->pages[indices[n]].data, volume_.block_bytes_);
                        if (auto error = writer_.write(writer_.context,
                                                       uint64_t(page.block) * volume_.block_bytes_,
                                                       work_->publish_buffer, 4096))
                            return fail(error);
                        for (unsigned n = 0; n < count; ++n)
                            work_->pages[indices[n]].dirty = false;
                        __atomic_add_fetch(&counters().committed_pages, uint64_t(count - 1),
                                           __ATOMIC_RELAXED);
                    } else if (auto error = writer_.write(
                                   writer_.context, uint64_t(page.block) * volume_.block_bytes_,
                                   page.data, volume_.block_bytes_))
                        return fail(error);
                }
            }
        }
        // Buffered metadata and data become visible under one publication gate.
        // Dirty pressure supplies progress; a bounded edit is not a durability
        // boundary. The mount-wide generation survives individual cache writeback.
        if (writer_.defer_metadata)
            mark_pending();
        publication.finish();
        if (writer_.defer_metadata && !synchronous)
            return failure();
        if (!writer_.defer_metadata && pass == 1 && !fresh && !durable && writer_.defer_data) {
            mark_pending();
            return failure();
        }
        __atomic_add_fetch(&counters().fences, uint64_t(1), __ATOMIC_RELAXED);
        if (auto error = writer_.sync(writer_.context))
            return fail(error);
    }
    return 0;
}

long Mutator::open(Writer writer, Workspace& geometry, MutationWorkspace& scratch, Format format,
                   ext4::JournalOptions options) {
    if (mounted_ || work_)
        return -TU_EBUSY;
    if (!writer.write || !writer.sync || !writer.poison ||
        bool(writer.begin_edit) != bool(writer.end_edit))
        return -TU_EINVAL;
    if (auto error = volume_.load(writer.reader, geometry, false, format, true))
        return error;
    if (!geometry.prepare_reservations(volume_.group_count_)) {
        volume_ = {};
        return -TU_ENOMEM;
    }
    writer_ = writer;
    work_ = &scratch;
    volume_.reader_ = {this, writer.reader.sectors, writer.reader.sector_bytes,
                       [](void* p, uint64_t offset, void* out, size_t bytes) {
                           auto& self = *static_cast<Mutator*>(p);
                           return !self.failure() && !self.read(offset, out, bytes);
                       }};
    wall_seconds_ = options.wall_seconds;
    options.resolve(volume_.journal_defaults());
    if ((options.require_journal && !volume_.journaled()) ||
        (options.require_fast && (!volume_.fast_commit() || !options.fast)))
        return -TU_ENOTSUP;
    if (volume_.journaled()) {
        if (auto error = journal_.open(writer, geometry.journal_map, volume_.block_bytes_,
                                       volume_.journal_blocks_, volume_.uuid_,
                                       volume_.compat_ & ext4::fast_commit, options))
            return error;
    } else if (options.data != ext4::DataMode::ordered)
        return -TU_EINVAL;
    // A successful open establishes a durable unclean epoch before any mutation.
    if (auto error = mount_state(false))
        return fail(error);
    if (journal_.active())
        if (auto error = journal_.start())
            return fail(error);
    mounted_ = true;
    return 0;
}

bool Mutator::synced(uint64_t through) const {
    // A full domain fence revokes writable PTEs, drains all data (including
    // data=writeback) and seals the log before publishing clean_epoch_. Every
    // new edit, including page_mkwrite, advances dirty_epoch_ before returning.
    // A timed log commit alone cannot make this promise. Retaining committed
    // images for later home checkpointing is independent of durability.
    return journal_.active() && __atomic_load_n(&clean_epoch_, __ATOMIC_ACQUIRE) >= through &&
           !failure();
}

long Mutator::sync() {
    if (auto error = failure())
        return error;
    if (!mounted_ || active_)
        return -TU_EINVAL;
    const auto through = dirty_epoch();
    const auto error = journal_.active() ? journal_.sync() : writer_.sync(writer_.context);
    if (!error)
        cleaned(through);
    return error && (error != -TU_EAGAIN || journal_.failure()) ? fail(error) : error;
}

long Mutator::close() {
    if (auto error = failure())
        return error;
    if (!mounted_)
        return 0;
    if (orphans_)
        return -TU_EBUSY; // A clean superblock promises an empty orphan file and chain.
    if (auto error = sync())
        return error;
    if (journal_.active())
        if (auto error = journal_.close())
            return fail(error);
    if (auto error = mount_state(true))
        return fail(error);
    mounted_ = false;
    return 0;
}

void Mutator::publish_placement() {
    for (unsigned i = 0; i < work_->changed_count; ++i)
        volume_.work_->placement.add(work_->changed[i]);
}

long Mutator::counts(uint32_t group, int blocks, int inodes, int directories) {
    // A failed edit never affects the next directory's placement. Coalesce
    // neighbouring groups in the private workspace before publication.
    const auto& placement = volume_.work_->placement;
    if (placement.active()) {
        const auto index = placement.index(group);
        unsigned slot = 0;
        while (slot < work_->changed_count && work_->changed[slot].index != index)
            ++slot;
        if (slot == work_->changed_count) {
            if (slot == MutationWorkspace::capacity)
                return -TU_E2BIG;
            work_->changed[work_->changed_count++] = {index, 0, 0, 0};
        }
        auto& d = work_->changed[slot];
        d.blocks += blocks;
        d.inodes += inodes;
        d.directories += directories;
    }
    if (concurrent_.group) {
        uint8_t descriptor[32];
        const auto where = volume_.descriptor_offset(group);
        if (auto error = read(where, descriptor, sizeof(descriptor)))
            return error;
        uint32_t a, b, c;
        if (!adjusted(u16(descriptor + 12), blocks, volume_.per_group_, a) ||
            !adjusted(u16(descriptor + 14), inodes, volume_.inodes_per_group_, b) ||
            !adjusted(u16(descriptor + 16), directories, volume_.inodes_per_group_, c))
            return -TU_EIO;
        p16(descriptor + 12, a);
        p16(descriptor + 14, b);
        p16(descriptor + 16, c);
        if (auto error = patch(where, descriptor, sizeof(descriptor)))
            return error;
        block_delta_ += blocks;
        inode_delta_ += inodes;
        return 0;
    }
    uint8_t super[20], descriptor[32];
    const auto where = volume_.descriptor_offset(group);
    if (read(1024, super, sizeof(super)) || read(where, descriptor, sizeof(descriptor)))
        return -TU_EIO;
    uint8_t high[4]{};
    if (volume_.blocks_ > UINT32_MAX && read(1024 + 344, high, sizeof(high)))
        return -TU_EIO;
    const auto a = int64_t(ext4::combine(u32(super + 12), u32(high))) + blocks;
    uint32_t b, c, d, e;
    if (a < 0 || uint64_t(a) > volume_.blocks_ ||
        !adjusted(u32(super + 16), inodes, volume_.inodes_, b) ||
        !adjusted(u16(descriptor + 12), blocks, volume_.per_group_, c) ||
        !adjusted(u16(descriptor + 14), inodes, volume_.inodes_per_group_, d) ||
        !adjusted(u16(descriptor + 16), directories, volume_.inodes_per_group_, e))
        return -TU_EIO;
    p32(super + 12, a);
    p32(super + 16, b);
    p16(descriptor + 12, c);
    p16(descriptor + 14, d);
    p16(descriptor + 16, e);
    if (auto error = patch(1024, super, sizeof(super)))
        return error;
    if (volume_.blocks_ > UINT32_MAX) {
        p32(high, uint64_t(a) >> 32);
        if (auto error = patch(1024 + 344, high, sizeof(high)))
            return error;
    }
    return patch(where, descriptor, sizeof(descriptor));
}

long Mutator::allocate_block(uint32_t preferred, uint64_t& output, bool reserved) {
    unsigned count = 1;
    return allocate_run(preferred, output, count, reserved);
}

long Mutator::allocate_run(uint32_t preferred, uint64_t& output, unsigned& requested, bool reserved,
                           Inode* owner, unsigned window_size, Fill fill) {
    reserved_allocation_ |= reserved;
    uint8_t super[348];
    // Sample the high words in the same admitted read as the low words.
    const bool wide = volume_.blocks_ > UINT32_MAX;
    if (read(1024, super, wide ? sizeof(super) : 16))
        return -TU_EIO;
    const auto floor = reserved ? 0 : ext4::combine(u32(super + 8), wide ? u32(super + 340) : 0);
    const auto available = ext4::combine(u32(super + 12), wide ? u32(super + 344) : 0);
    if (available <= floor)
        return -TU_ENOSPC;
    const auto wanted = requested < available - floor ? requested : available - floor;
    const auto starting = preferred == allocation_preferred_ ? allocation_group_ : preferred;
    // Linux mballoc normalizes an interrupted stream before searching for
    // another run. An advisory group window spaces such streams without
    // reserving free blocks. Keep that goal when crossing a group boundary.
    const bool growing = owner && owner->allocation_end && owner->size;
    const auto locality = (growing ? 2u << 20 : 16u << 10) / volume_.block_bytes_;
    const auto goal = volume_.format_ == Format::ext4 && owner && fill != Fill::unwritten
                          ? (window_size < locality ? window_size : locality)
                          : 0u;
    const uint64_t groups = volume_.group_count_;
    uint64_t probes = groups;
    for (uint64_t n = 0; n < probes; ++n) {
        __atomic_add_fetch(&counters().allocation_groups, uint64_t(1), __ATOMIC_RELAXED);
        const auto group = unsigned((starting + n) % groups);
        const auto start = volume_.first_ + uint64_t(group) * volume_.per_group_;
        const uint32_t limit = start + volume_.per_group_ < volume_.blocks_
                                   ? volume_.per_group_
                                   : volume_.blocks_ - start;
        auto& hints = volume_.work_->reservations[group];
        auto crowded = [&](uint32_t bit) { return bit >= limit || goal > limit - bit; };
        // Rank only. Avoid taking leases or initializing a lazy bitmap
        // in every group between us and a useful placement.
        if (probes > groups && n < groups && crowded(hints.cursor()))
            continue;
        uint8_t free_count[2];
        const auto descriptor = volume_.descriptor_offset(group);
        if (concurrent_.group) {
            if (read_live(descriptor + 12, free_count, 2))
                return -TU_EIO;
            if (!u16(free_count))
                continue;
        }
        // Acquires the group lease before reading or changing its shared hints.
        if (auto error = read(descriptor + 12, free_count, 2))
            return error;
        if (!u16(free_count))
            continue;
        uint8_t* bits;
        if (auto error = prepare_bitmap(group, false, bits))
            return error;
        const auto cursor = hints.cursor();
        // A cursor never withholds space. Try the previous extent's end,
        // then the group cursor and wrap once. A block freed by this same
        // edit is clear in the bitmap but cannot be reused until publication.
        const bool continuation =
            owner && window_size && owner->allocation_group == group && owner->allocation_end &&
            owner->allocation_next < limit &&
            !((bits[owner->allocation_next / 8] >> (owner->allocation_next % 8)) & 1);
        // Wrapping the shared cursor through still-growing files turns
        // synchronized appends into interleaved one-block extents. Prefer
        // another group if there is space elsewhere for a complete window.
        // If the goal fails, repeat the ordinary complete search without
        // any preference. Stale hints must never manufacture ENOSPC.
        if (!n && goal && !continuation && groups > 1 && crowded(cursor) &&
            available >= uint64_t(u16(free_count)) + goal) {
            probes += groups;
            continue;
        }
        const auto hint = continuation ? owner->allocation_next : cursor < limit ? cursor : 0;
        for (unsigned pass = 0; pass < 2; ++pass) {
            auto scan = pass ? 0u : hint;
            const auto stop = pass ? hint : limit;
            while (scan < stop) {
                const auto bit = bitmap::find(bits, scan, stop, false);
                __atomic_add_fetch(&counters().allocation_bits, uint64_t(bit - scan + (bit < stop)),
                                   __ATOMIC_RELAXED);
                if (bit == stop)
                    break;
                const auto first = start + bit;
                const unsigned end = wanted < limit - bit ? bit + wanted : limit;
                auto count = bitmap::find(bits, bit, end, true) - bit;
                for (unsigned i = 0; i < work_->retired_count; ++i) {
                    const auto& run = work_->retired[i];
                    if (run.first <= first && first - run.first < run.count) {
                        scan = bit + run.count - (first - run.first);
                        count = 0;
                        break;
                    }
                    if (run.first > first && run.first - first < count)
                        count = run.first - first;
                }
                if (!count)
                    continue;
                // This run lies in the one leased group. Validate the whole
                // interval against ext4 system zones once, including FLEX_BG.
                if (volume_.format_ == Format::ext4) {
                    const auto& zones = volume_.work_->zones;
                    const auto* next = zones.lower(first);
                    const auto resize = volume_.resize_indirect_;
                    if ((next != zones.end() && next->start < uint64_t(first) + count) ||
                        (resize >= first && resize - first < count))
                        return -TU_EIO;
                }
                if (volume_.format_ == Format::ext4 && count > work_->used) {
                    // An unwritten extent can cover an entire bitmap. Check
                    // overlap against the small edit, not every requested block.
                    for (unsigned i = 0; i < work_->used; ++i)
                        if (work_->pages[i].block - first < count)
                            return -TU_EIO;
                } else {
                    for (unsigned i = 0; i < count; ++i)
                        if ((volume_.format_ != Format::ext4 && volume_.structural(first + i)) ||
                            staged(first + i) >= 0)
                            return -TU_EIO;
                }
                bitmap::fill(bits, bit, bit + count, true);
                if (auto error = counts(group, -int(count), 0))
                    return error;
                // The bitmap and group lease already prove the whole run.
                // Avoid another per-block descriptor lookup and lease attempt.
                if (fill != Fill::unwritten) {
                    if (count > MutationWorkspace::capacity - work_->used)
                        return -TU_E2BIG;
                    for (unsigned i = 0; i < count; ++i) {
                        auto& page = add_stage(first + i, true, true);
                        if (fill == Fill::zero)
                            __builtin_memset(page.data, 0, volume_.block_bytes_);
                    }
                }
                // Like ext4_mb_normalize_request, start with a small window
                // and increase it with the observed file size. These are
                // suggestions only. Another allocation may fill any gap.
                const auto next = bit + count;
                if (owner && window_size) {
                    if (!continuation || next > owner->allocation_end) {
                        unsigned span = window_size;
                        if (volume_.format_ == Format::ext4) {
                            unsigned prediction = 16384 / volume_.block_bytes_;
                            const auto blocks = owner->size / volume_.block_bytes_ + count;
                            while (prediction < span && prediction < blocks)
                                prediction *= 2;
                            if (!continuation && prediction < goal)
                                prediction = goal;
                            if (prediction < span)
                                span = prediction;
                        }
                        if (span < count)
                            span = count;
                        owner->allocation_end = bit + (span < limit - bit ? span : limit - bit);
                        // Extending an earlier window should not pull the
                        // allocator back into newer streams' free tails.
                        if (!goal || !continuation || owner->allocation_end >= cursor)
                            hints.suggest(owner->allocation_end);
                    }
                    owner->allocation_next = next;
                } else {
                    if (owner)
                        owner->allocation_end = 0;
                    hints.suggest(next);
                }
                allocation_group_ = group;
                allocation_preferred_ = preferred;
                requested = count;
                output = first;
                return 0;
            }
        }
    }
    return -TU_ENOSPC;
}

long Mutator::free_block(uint64_t block) {
    if (work_->retired_count == MutationWorkspace::capacity)
        return -TU_E2BIG;
    if (auto error = volume_.allocated(block))
        return error;
    const auto group = (block - volume_.first_) / volume_.per_group_;
    const auto bit = (block - volume_.first_) % volume_.per_group_;
    const auto offset =
        uint64_t(volume_.groups_[group].block_bitmap) * volume_.block_bytes_ + bit / 8;
    uint8_t value;
    if (read(offset, &value, 1))
        return -TU_EIO;
    value &= ~(1u << (bit % 8));
    if (auto error = patch(offset, &value, 1))
        return error;
    // Reclamation walks backwards. Coalesce adjacent frees without reserving
    // one ledger entry per data block; fragmented runs stay independently owned.
    bool merged = false;
    for (unsigned i = 0; i < work_->retired_count; ++i) {
        auto& run = work_->retired[i];
        if (uint64_t(block) + 1 == run.first) {
            run.first = block;
            ++run.count;
            merged = true;
            break;
        }
        if (uint64_t(run.first) + run.count == block) {
            ++run.count;
            merged = true;
            break;
        }
    }
    if (!merged)
        work_->retired[work_->retired_count++] = {block, 1};
    ++work_->retired_blocks;
    allocation_preferred_ = UINT32_MAX;
    volume_.work_->reservations[group].suggest(bit);
    return counts(group, 1, 0);
}

long Mutator::store(Inode& node) {
#if !__STDC_HOSTED__
    storage_profile::Scope profile(storage_profile::Phase::ext2_store);
#endif
    if ((node.mode & TU_S_IFMT) == TU_S_IFDIR)
        volume_.invalidate_directory(node.number);
    const auto group = (node.number - 1) / volume_.inodes_per_group_;
    const auto local = (node.number - 1) % volume_.inodes_per_group_;
    const auto offset = uint64_t(volume_.groups_[group].table) * volume_.block_bytes_ +
                        uint64_t(local) * volume_.inode_bytes_;
    auto* data = work_->publish_buffer;
    if (read(offset, data, volume_.inode_bytes_))
        return -TU_EIO;
    p16(data, node.mode);
    p16(data + 2, node.uid);
    p16(data + 24, node.gid);
    p16(data + 120, node.uid >> 16);
    p16(data + 122, node.gid >> 16);
    p32(data + 4, uint32_t(node.size));
    const auto type = node.mode & TU_S_IFMT;
    const bool high_size =
        type == TU_S_IFREG || (type == TU_S_IFDIR && (volume_.incompat_ & ext4::large_dir));
    p32(data + 108, high_size ? uint32_t(node.size >> 32) : 0);
    if (auto e = node.atime.store(volume_.format_, data, volume_.inode_bytes_, 8, 140))
        return e;
    if (auto e = node.ctime.store(volume_.format_, data, volume_.inode_bytes_, 12, 132))
        return e;
    if (auto e = node.mtime.store(volume_.format_, data, volume_.inode_bytes_, 16, 136))
        return e;
    p16(data + 26, node.links);
    if (node.sectors > volume_.sector_limit())
        return -TU_EFBIG;
    p32(data + 28, node.sectors);
    if (volume_.readonly_ & ext4::huge_file)
        p16(data + 116, node.sectors >> 32);
    p32(data + 32, node.flags);
    p32(data + 104, node.xattr);
    if (volume_.incompat_ & ext4::wide)
        p16(data + 118, node.xattr >> 32);
    if (node.fast_link) {
        for (unsigned i = 0; i < 60; ++i)
            data[40 + i] = uint8_t(node.inline_link[i]);
    } else
        for (unsigned i = 0; i < 15; ++i)
            p32(data + 40 + i * 4, node.blocks[i]);
    volume_.checksums_.seal_inode(node.number, data, volume_.inode_bytes_);
    return patch(offset, data, volume_.inode_bytes_);
}

long Mutator::ensure(Inode& node, uint64_t logical, uint64_t& result, bool reserved,
                     uint64_t supplied) {
    if (node.flags & ext4::extent_inode) {
        if (logical >= UINT32_MAX)
            return -TU_EFBIG;
        if (supplied)
            result = supplied;
        else if (auto e = allocate_block(inode_group(node.number), result, reserved))
            return e;
        return extent_edit(node, logical, result, 1, reserved);
    }
    const uint64_t n = volume_.block_bytes_ / 4;
    unsigned slot = 0, depth = 0;
    if (logical < 12)
        slot = unsigned(logical);
    else if ((logical -= 12) < n) {
        slot = 12;
        depth = 1;
    } else if ((logical -= n) < n * n) {
        slot = 13;
        depth = 2;
    } else if ((logical -= n * n) < n * n * n) {
        slot = 14;
        depth = 3;
    } else
        return -TU_EFBIG;
    uint64_t block = node.blocks[slot];
    uint64_t parent = 0;
    for (;;) {
        if (!block) {
            if (node.sectors > volume_.sector_limit() - volume_.block_bytes_ / 512)
                return -TU_EFBIG;
            if (!depth && supplied)
                block = supplied;
            else if (auto error = allocate_block(node.allocation_group == UINT32_MAX
                                                     ? (node.number - 1) / volume_.inodes_per_group_
                                                     : node.allocation_group,
                                                 block, reserved))
                return error;
            if (block > UINT32_MAX)
                return -TU_EFBIG; // Legacy indirect entries encode only 32 bits.
            node.sectors += volume_.block_bytes_ / 512;
            if (parent) {
                uint8_t raw[4];
                p32(raw, block);
                if (auto error = patch(parent, raw, 4))
                    return error;
            } else
                node.blocks[slot] = block;
        } else if (auto error = volume_.allocated(block))
            return error;
        if (!depth) {
            result = block;
            return 0;
        }
        uint64_t stride = 1;
        for (unsigned i = 1; i < depth; ++i)
            stride *= n;
        parent = uint64_t(block) * volume_.block_bytes_ + (logical / stride) * 4;
        uint8_t raw[4];
        if (read(parent, raw, 4))
            return -TU_EIO;
        block = u32(raw);
        logical %= stride;
        --depth;
    }
}

long Mutator::write(Inode& original, uint64_t offset, const void* source, size_t bytes,
                    Timestamp now, bool reserved, bool synchronous, unsigned reservation_blocks) {
    if (!source && bytes)
        return -TU_EINVAL;
    return edit_file(original, offset, source, bytes, now, reserved, synchronous,
                     reservation_blocks);
}

long Mutator::reserve(Inode& original, uint64_t offset, size_t bytes, Timestamp now,
                      unsigned reservation_blocks, unsigned mode) {
    if (mode & ~(TU_FALLOC_FL_KEEP_SIZE | TU_FALLOC_FL_PUNCH_HOLE | TU_FALLOC_FL_ZERO_RANGE))
        return -TU_ENOTSUP;
    if ((mode & TU_FALLOC_FL_PUNCH_HOLE) &&
        mode != (TU_FALLOC_FL_KEEP_SIZE | TU_FALLOC_FL_PUNCH_HOLE))
        return -TU_EINVAL;
    if (mode && !(original.flags & ext4::extent_inode))
        return -TU_ENOTSUP;
    return edit_file(original, offset, nullptr, bytes, now, false, false, reservation_blocks, mode);
}

long Mutator::edit_file(Inode& original, uint64_t offset, const void* source, size_t bytes,
                        Timestamp now, bool reserved, bool synchronous, unsigned reservation_blocks,
                        unsigned mode) {
    if (auto error = failure())
        return error;
    if (!mounted_ || active_ || reservation_blocks > 4096 * 8)
        return -TU_EINVAL;
    if ((original.mode & TU_S_IFMT) != TU_S_IFREG)
        return -TU_EINVAL;
    if (auto error = original.may_change(source && offset == original.size))
        return error;
    const auto max_size = volume_.max_file_size(original);
    const bool punch = mode & TU_FALLOC_FL_PUNCH_HOLE;
    const bool zero = mode & TU_FALLOC_FL_ZERO_RANGE;
    const bool keep = mode & TU_FALLOC_FL_KEEP_SIZE;
    const bool preallocate = !source && (original.flags & ext4::extent_inode);
    const auto batch_blocks =
        preallocate ? ext4::unwritten_limit : file_pages::WritePage::payload_pages;
    if (bytes > batch_blocks * volume_.block_bytes_ || offset > max_size ||
        bytes > max_size - offset)
        return -TU_EFBIG;
    if (!bytes)
        return 0;
    if (punch && offset >= original.size)
        return long(bytes);
    if (auto error = strip_privileges(original, now))
        return error;
    Edit edit(*this);
    Inode node = original;
    // An imported file's last allocated block may contain stale bytes after EOF.
    // Exposing a gap must zero those bytes as well as newly allocated blocks.
    if (!keep && ((source || zero) ? offset : offset + bytes) > node.size &&
        node.size % volume_.block_bytes_) {
        uint64_t tail;
        if (auto error = volume_.map(node, node.size / volume_.block_bytes_, tail))
            return error;
        if (tail) {
            uint8_t* data;
            if (auto error = stage(tail, data, true))
                return error;
            work_->pages[staged(tail)].logical = node.size / volume_.block_bytes_;
            for (unsigned i = unsigned(node.size % volume_.block_bytes_); i < volume_.block_bytes_;
                 ++i)
                data[i] = 0;
        }
    }
    Volume::MappingScratch mapping;
    uint64_t physical, run_first = 0;
    unsigned run_left = 0;
    size_t done = 0;
    if (punch || zero) {
        const auto end = punch ? volume_.punch_end(node, offset + bytes) : offset + bytes;
        if (auto e = extent_clear(node, offset, end, punch, reservation_blocks))
            return e;
        done = bytes;
    } else if (preallocate) {
        const auto end = (offset + bytes - 1) / volume_.block_bytes_ + 1;
        if (auto e = extent_reserve(node, offset / volume_.block_bytes_, end, reservation_blocks))
            return e;
        done = bytes;
    }
    while (done < bytes) {
        const auto at = offset + done;
        const auto logical = at / volume_.block_bytes_;
        uint64_t mapped = 0;
        if (!run_left) {
            if (auto error = volume_.map(node, logical, mapped, &mapping))
                return error;
            if (!mapped && mapping.unwritten_start) {
                const auto last = (offset + bytes - 1) / volume_.block_bytes_;
                run_left = (mapping.end < last + 1 ? mapping.end : last + 1) - logical;
                run_first = mapping.unwritten_start + logical - mapping.first;
                for (unsigned i = 0; i < run_left; ++i) {
                    if (auto e = volume_.allocated(run_first + i))
                        return e;
                    uint8_t* data;
                    if (auto e = stage(run_first + i, data, true, true))
                        return e;
                    __builtin_memset(data, 0, volume_.block_bytes_);
                }
            } else if (!mapped) {
                unsigned holes = 1;
                const auto last = (offset + bytes - 1) / volume_.block_bytes_;
                while (logical + holes <= last) {
                    if (auto error = volume_.map(node, logical + holes, mapped, &mapping))
                        return error;
                    if (mapped || mapping.unwritten_start)
                        break;
                    ++holes;
                }
                const auto group = node.allocation_group == UINT32_MAX ? inode_group(node.number)
                                                                       : node.allocation_group;
                if (auto error = allocate_run(
                        group, run_first, holes, reserved, &node, reservation_blocks,
                        !source || offset % volume_.block_bytes_ || bytes % volume_.block_bytes_
                            ? Fill::zero
                            : Fill::replace))
                    return error;
                mapped = 0;
                run_left = holes;
                node.allocation_group = (run_first - volume_.first_) / volume_.per_group_;
            }
            if (run_left && (node.flags & ext4::extent_inode)) {
                if (auto e = extent_edit(node, logical, run_first, run_left, reserved))
                    return e;
                mapping.first = mapping.end = 0;
            }
        }
        const auto supplied = run_left ? run_first++ : 0;
        if (run_left)
            --run_left;
        if (supplied && (node.flags & ext4::extent_inode))
            physical = supplied;
        else if (mapped && !supplied)
            physical = mapped; // map() already authenticated the complete existing chain.
        else {
            // Allocation can replace a missing ancestor or leaf. Never reuse a
            // pre-allocation path proof; bitmap references point to staged bytes.
            mapping.first = mapping.end = 0;
            if (auto error = ensure(node, logical, physical, reserved, supplied))
                return error;
        }
        const auto within = at % volume_.block_bytes_;
        const auto amount = bytes - done < volume_.block_bytes_ - within
                                ? bytes - done
                                : volume_.block_bytes_ - within;
        if (!source) {
            // allocate_run() initialized every byte of a fresh data block. An
            // already mapped block has nothing to publish for this reservation.
            if (supplied)
                work_->pages[staged(physical)].logical = logical;
            done += amount;
            continue;
        }
        if (!within && amount == volume_.block_bytes_) {
            if (!supplied) {
                uint8_t* data;
                if (auto error = stage(physical, data, true, false, true))
                    return error;
            }
            const auto slot = staged(physical);
            if (slot < 0 || work_->pages[slot].logical != UINT64_MAX)
                return -TU_EIO;
            auto& page = work_->pages[slot];
            page.logical = logical;
            const auto* input = static_cast<const uint8_t*>(source) + done;
            if (amount == 4096 && writer_.prepare_pages)
                page.borrowed = input;
            else
                __builtin_memcpy(page.data, input, amount);
            done += amount;
            continue;
        } else if (auto error = patch(uint64_t(physical) * volume_.block_bytes_ + within,
                                      static_cast<const uint8_t*>(source) + done, amount))
            return error;
        work_->pages[staged(physical)].logical = logical;
        done += amount;
    }
    if (!keep && offset + bytes > node.size)
        node.size = offset + bytes;
    if (!source && !zero && !punch && node.size == original.size &&
        node.sectors == original.sectors)
        return long(bytes);
    node.mode &= ~06000u;
    node.mtime = node.ctime = now;
    if (auto error = store(node))
        return error;
    if (auto error = prepare_file(node))
        return error;
    const bool durable = synchronous || node.size != original.size ||
                         node.sectors != original.sectors || (original.mode & 06000u);
    // A reservation has no initialized data pages from which to derive
    // ADD_RANGE records. Log its extent and bitmap changes together.
    if (auto error = commit(durable, synchronous, preallocate ? nullptr : &node))
        return error;
    original = node;
    return long(bytes);
}

long Mutator::trim(Inode& node, uint32_t& block, unsigned depth, uint64_t base, uint64_t keep,
                   bool& changed, unsigned budget, uint64_t& cursor) {
    if (!block || base >= cursor)
        return 0;
    // Leave room for a complete descent, bitmap/count edits, inode publication
    // and up to three newly empty ancestors. Never abandon a half-staged free.
    if (changed && (work_->retired_blocks >= budget || work_->retired_count >= 60 ||
                    work_->used > MutationWorkspace::capacity - 8))
        return 0;
    if (auto error = volume_.allocated(block))
        return error;
    if (!depth) {
        if (base < keep)
            return 0;
        if (node.sectors < volume_.block_bytes_ / 512)
            return -TU_EIO;
        if (auto error = free_block(block))
            return error;
        block = 0;
        node.sectors -= volume_.block_bytes_ / 512;
        changed = true;
        cursor = base;
        return 0;
    }
    uint8_t* data;
    if (auto error = stage(block, data))
        return error;
    const uint64_t n = volume_.block_bytes_ / 4;
    uint64_t stride = 1;
    for (unsigned i = 1; i < depth; ++i)
        stride *= n;
    bool any = false;
    // Entries above cursor were already detached by earlier committed edits.
    // Resume at the surviving boundary instead of rescanning their zero slots.
    const auto remaining = cursor - base;
    const auto start = remaining / stride + bool(remaining % stride);
    for (unsigned i = unsigned(start < n ? start : n); i--;) {
        auto child = u32(data + i * 4);
        if (child && base + uint64_t(i + 1) * stride > keep) {
            if (auto error = trim(node, child, depth - 1, base + uint64_t(i) * stride, keep,
                                  changed, budget, cursor))
                return error;
            if (child != u32(data + i * 4)) {
                uint8_t raw[4];
                p32(raw, child);
                if (auto error = patch(uint64_t(block) * volume_.block_bytes_ + i * 4, raw, 4))
                    return error;
            }
        }
        any |= child != 0;
    }
    if (!any) {
        if (node.sectors < volume_.block_bytes_ / 512)
            return -TU_EIO;
        if (auto error = free_block(block))
            return error;
        block = 0;
        node.sectors -= volume_.block_bytes_ / 512;
        changed = true;
    }
    return 0;
}

long Mutator::truncate(Inode& original, uint64_t size, Timestamp now, unsigned reclaim_blocks,
                       bool resident_boundary) {
    if (!reclaim_blocks || reclaim_blocks > 4096)
        return -TU_EINVAL;
    if (auto error = failure())
        return error;
    if (!mounted_ || active_ || (original.mode & TU_S_IFMT) != TU_S_IFREG)
        return -TU_EINVAL;
    if (auto error = original.may_change())
        return error;
    const uint64_t n = volume_.block_bytes_ / 4;
    if (size > volume_.max_file_size(original))
        return -TU_EFBIG;
    if (auto error = strip_privileges(original, now))
        return error;
    uint64_t cursor = UINT64_MAX;

    // Like ext4_truncate, leave the target size and an orphan reference
    // together whenever block release spans transactions. Recovery can then
    // finish a shrink, including if the log fills between two batches.
    struct Shrink {
        Mutator& owner;
        bool recorded = false;

        ~Shrink() {
            // A partial shrink must never be marked clean or followed by a
            // grow exposing blocks which were pending release.
            if (recorded)
                owner.fail(-TU_EIO);
        }
    } shrink{*this};

    bool again;
    do {
        Edit edit(*this);
        Inode node = original;
        again = false;
        if (size != node.size) {
            const auto tail_size = size < node.size ? size : node.size;
            const auto within = tail_size % volume_.block_bytes_;
            uint64_t block;
            if (within) {
                if (auto error = volume_.map(node, tail_size / volume_.block_bytes_, block))
                    return error;
                if (block) {
                    uint8_t* data;
                    if (auto error = stage(block, data, true))
                        return error;
                    work_->pages[staged(block)].logical = tail_size / volume_.block_bytes_;
                    for (unsigned i = unsigned(within); i < volume_.block_bytes_; ++i)
                        data[i] = 0;
                }
            }
        }
        const auto keep = (size + volume_.block_bytes_ - 1) / volume_.block_bytes_;
        if (node.flags & ext4::extent_inode) {
            // Growing into a KEEP_SIZE reservation must not release the
            // unwritten part which still lies beyond the new EOF.
            if (size <= node.size)
                if (auto e = extent_trim(node, keep, again, reclaim_blocks))
                    return e;
        } else {
            uint64_t bases[15];
            for (unsigned i = 0; i < 12; ++i)
                bases[i] = i;
            bases[12] = 12;
            bases[13] = 12 + n;
            bases[14] = 12 + n + n * n;
            for (unsigned i = 15; i--;)
                if (auto error = trim(node, node.blocks[i], i < 12 ? 0 : i - 11, bases[i], keep,
                                      again, reclaim_blocks, cursor))
                    return error;
        }
        // Unlinked inodes stay tracked until last close. Release a linked
        // inode's temporary entry on the final batch and restore i_dtime
        // in case the orphan file had overflowed into the legacy chain.
        const bool track = again && node.links && volume_.journaled();
        if (track != shrink.recorded) {
            if (auto e = orphan(node, track))
                return e;
            if (!track) {
                size_t bytes;
                uint64_t where;
                uint32_t zero = 0;
                if (auto e = volume_.inode_storage(node.number, where, bytes))
                    return e;
                if (auto e = patch(where + 20, &zero, sizeof(zero)))
                    return e;
            }
        }
        node.size = size;
        node.mode &= ~06000u;
        node.mtime = node.ctime = now;
        if (auto error = store(node))
            return error;
        const auto boundary =
            resident_boundary && size < original.size && size % 4096 ? size / 4096 : UINT64_MAX;
        if (auto error = prepare_file(node, boundary))
            return error;
        if (auto error = commit())
            return error;
        shrink.recorded = track;
        original = node;
        if (writer_.checkpoint)
            writer_.checkpoint(writer_.context);
    } while (again);
    return 0;
}
}

namespace kernel::ext2 {
namespace {
long name_size(const char* name) {
    if (!name || !*name || (name[0] == '.' && (!name[1] || (name[1] == '.' && !name[2]))))
        return -TU_EINVAL;
    unsigned n = 0;
    while (name[n]) {
        if (n == TU_NAME_MAX)
            return -TU_ENAMETOOLONG;
        if (name[n++] == '/')
            return -TU_EINVAL;
    }
    return n;
}

bool same_name(const char* a, const char* b) {
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}

}

long Mutator::allocate_inode(const Inode& parent, const char* name, unsigned length, Inode& node) {
#if !__STDC_HOSTED__
    storage_profile::Scope profile(storage_profile::Phase::ext2_ialloc);
#endif
    auto preferred = inode_group(parent.number);
    const auto& placement = volume_.work_->placement;
    if (placement.active() && (node.mode & TU_S_IFMT) == TU_S_IFDIR) {
        const bool top = parent.number == 2 || (parent.flags & TU_FS_TOPDIR_FL);
        uint32_t hash = 0;
        if (top && !htree::hash(name, length, volume_.hash_seed_, 1, hash))
            return -TU_EINVAL;
        preferred =
            placement.start(preferred, top, hash, volume_.per_group_, volume_.inodes_per_group_);
    }
    for (unsigned n = 0; n < volume_.group_count_; ++n) {
        __atomic_add_fetch(&counters().allocation_groups, uint64_t(1), __ATOMIC_RELAXED);
        const auto group = (preferred + n) % volume_.group_count_;
        const auto start = group * volume_.inodes_per_group_;
        const auto remaining = volume_.inodes_ - start;
        const auto limit =
            remaining < volume_.inodes_per_group_ ? remaining : volume_.inodes_per_group_;
        uint8_t* bits;
        const auto& g = volume_.groups_[group];
        uint8_t available[2];
        if (auto error = read(volume_.descriptor_offset(group) + 14, available, 2))
            return error;
        if (!u16(available))
            continue;
        if (auto error = prepare_bitmap(group, true, bits))
            return error;
        auto& hint = volume_.work_->reservations[group].inode_hint;
        // Exclude the reserved prefix even on an inconsistent bitmap.
        const auto reserved = volume_.first_inode_ - 1;
        const unsigned first = start >= reserved ? 0 : reserved - start;
        if (first >= limit)
            continue;
        const auto cursor = hint >= first && hint < limit ? hint : first;
        auto bit = bitmap::find(bits, cursor, limit, false);
        if (bit == limit) {
            bit = bitmap::find(bits, first, cursor, false);
            if (bit == cursor)
                continue;
        }
        const auto number = start + bit + 1;
        if (!volume_.ordinary_inode(number))
            return -TU_EIO;
        const auto per_block = volume_.block_bytes_ / volume_.inode_bytes_;
        const auto table = g.table + bit / per_block;
        const auto within = (bit % per_block) * volume_.inode_bytes_;
        const auto offset = table * volume_.block_bytes_ + within;
        const auto where = volume_.descriptor_offset(group) + 28;
        uint8_t unused[2]{};
        if (volume_.checksums_.groups()) {
            if (auto e = read(where, unused, 2))
                return e;
            if (u16(unused) > volume_.inodes_per_group_)
                return -TU_EIO;
        }
        // As in Linux ext4_get_inode_loc, use the resident bitmap to prove
        // we need no bytes from this table block. Requiring the untouched
        // tail as well preserves generation numbers when recycling slots.
        // Only the exclusive directory editor may replace a packed block.
        const bool untouched = u16(unused) >= volume_.inodes_per_group_ - bit;
        const bool fresh = !parent_ && !concurrent_.group && !within && untouched &&
                           per_block <= limit - bit &&
                           bitmap::find(bits, bit, bit + per_block, true) == bit + per_block;
        hint = bit + 1;
        bits[bit / 8] |= 1u << (bit % 8);
        if (auto error = counts(group, 0, -1, (node.mode & TU_S_IFMT) == TU_S_IFDIR ? 1 : 0))
            return error;
        if (untouched) {
            p16(unused, volume_.inodes_per_group_ - bit - 1);
            if (auto e = patch(where, unused, 2))
                return e;
        }
        auto* raw = work_->publish_buffer;
        if (fresh) {
            uint8_t* data;
            if (auto e = stage(table, data, true, true))
                return e;
            __builtin_memset(data, 0, volume_.block_bytes_);
        } else if (read(offset, raw, volume_.inode_bytes_))
            return -TU_EIO;
        // A lazy inode table may contain bytes from a previous filesystem.
        const uint32_t generation =
            fresh || (untouched && !(g.initial_flags & ext4::table_zeroed)) ? 0 : u32(raw + 100);
        if (generation == UINT32_MAX)
            return -TU_EOVERFLOW;
        __builtin_memset(raw, 0, volume_.inode_bytes_);
        node.generation = generation + 1;
        p32(raw + 100, node.generation);
        if (volume_.extra_bytes_) {
            p16(raw + 128, volume_.extra_bytes_);
            if (volume_.extra_bytes_ >= 20) {
                auto birth = node.ctime;
                if (auto e = birth.store(volume_.format_, raw, volume_.inode_bytes_, 144, 148))
                    return e;
            }
        }
        if (auto error = patch(offset, raw, volume_.inode_bytes_))
            return error;
        node.number = number;
        return 0;
    }
    return -TU_ENOSPC;
}

long Mutator::resolve_entry(const Inode& directory, const char* name, Volume::DirectoryMatch& match,
                            Inode& node) {
    if (auto error = volume_.lookup_entry(directory, name, match))
        return error;
    return volume_.load_entry(match, node);
}

long Mutator::add_entry(Inode& directory, const char* name, const Inode& node, NameState state,
                        Volume::Vacancy vacancy) {
#if !__STDC_HOSTED__
    storage_profile::Scope profile(storage_profile::Phase::ext2_insert);
#endif
    const auto length = name_size(name);
    if (length < 0)
        return length;
    if ((directory.mode & TU_S_IFMT) != TU_S_IFDIR)
        return -TU_ENOTDIR;
    if (auto error = directory.may_change(true))
        return error;
    const auto needed = (8 + unsigned(length) + 3) & ~3u;
    const auto bytes = volume_.block_bytes_;
    const bool indexed = directory.flags & htree::indexed;
    if (!vacancy.available()) {
        if (indexed) {
            if (auto e = indexed_add(directory, name, unsigned(length), node, state))
                return e;
            directory.index_proven = true;
            return 0;
        }
        Volume::DirectoryMatch match;
        const auto found = volume_.lookup_entry(directory, name, match, &vacancy);
        if (!found)
            return -TU_EEXIST;
        if (found != -TU_ENOENT)
            return found;
    }

    uint64_t block;
    unsigned slot = 0, span = 0;
    if (vacancy.available()) {
        // The epoch proves absence and HTree path selection. Read and
        // authenticate the live leaf again. A rename may just have cleared
        // its source inode in this same record, leaving its span unchanged.
        const auto logical = vacancy.offset_ / bytes;
        slot = vacancy.offset_ % bytes;
        const auto limit = volume_.leaf_bytes();
        if ((slot & 3) || slot > limit - 8 || (indexed && !logical) ||
            logical >= directory.size / bytes)
            return -TU_EIO;
        if (auto error = volume_.map(directory, logical, block))
            return error;
        if (!block)
            return -TU_EIO;
        uint8_t* leaf;
        if (auto error = stage(block, leaf, true))
            return error;
        if (auto error = volume_.check_directory(directory, logical, leaf))
            return error;
        auto* current = leaf + slot;
        const unsigned record = u16(current + 4);
        const unsigned size = volume_.incompat_ & 2 ? current[6] : u16(current + 6);
        const auto used = u32(current) ? (8 + size + 3) & ~3u : 0;
        if (record < 8 || (record & 3) || record > limit - slot || size > record - 8 ||
            size > TU_NAME_MAX || used + needed > record)
            return -TU_EIO;
        if (used)
            p16(current + 4, used);
        slot += used;
        span = record - used;
        if (indexed)
            directory.index_proven = true;
    } else {
        if ((volume_.compat_ & 0x20) && directory.size == volume_.block_bytes_) {
            if (auto error = convert_index(directory))
                return error;
            if (auto e = indexed_add(directory, name, unsigned(length), node, NameState::absent))
                return e;
            directory.index_proven = true;
            return 0;
        }
        if (directory.size >= volume_.max_directory_size(directory))
            return -TU_ENOSPC;
        span = volume_.leaf_bytes();
        if (auto error = ensure(directory, directory.size / bytes, block, true))
            return error;
        directory.size += bytes;
    }
    uint8_t raw[264]{};
    p32(raw, node.number);
    p16(raw + 4, span);
    p16(raw + 6, uint16_t(length));
    if (volume_.incompat_ & 2)
        raw[7] = uint8_t(file_type(node.mode));
    for (long i = 0; i < length; ++i)
        raw[8 + i] = uint8_t(name[i]);
    return directory_patch(directory, block, 0, slot, raw, needed);
}

// The caller resolved and authenticated this exact entry under the same
// namespace edit. Clearing the inode leaves all other record offsets stable,
// including the source of a same-directory replacement rename.
long Mutator::remove_entry(Inode& directory, const Volume::DirectoryMatch& match) {
    const auto offset = match.offset;
    uint8_t inode[4]{};
    uint64_t block;
    if (auto error = volume_.map(directory, offset / volume_.block_bytes_, block))
        return error;
    if (auto e = directory_patch(directory, block, 0, offset % volume_.block_bytes_, inode, 4))
        return e;
    // Removing a validated entry never changes the hash interval or tree.
    directory.index_proven = directory.flags & htree::indexed;
    return 0;
}

long Mutator::directory_empty(const Inode& node) const {
    uint64_t cursor = 0;
    Entry entry;
    for (;;) {
        const auto result = volume_.next(node, cursor, entry);
        if (result <= 0)
            return result;
        if (!same_name(entry.name, ".") && !same_name(entry.name, ".."))
            return -TU_ENOTEMPTY;
    }
}

// Linux fs/ext4/namei.c ext4_inc_count/ext4_dec_count. DIR_NLINK
// assigns one a special meaning for indexed directories. Once the exact
// count overflows, keep the sentinel even as children are removed.
long Mutator::change_subdirectories(Inode& directory, bool add) {
    if (volume_.uncounted(directory)) {
        if (directory.links == 1)
            return 0;
        if (add && directory.links >= volume_.link_limit()) {
            directory.links = 1;
            return 0;
        }
    }
    if (directory.links < 2 || (!add && directory.links == 2))
        return -TU_EIO;
    if (add && directory.links >= volume_.link_limit())
        return -TU_EMLINK;
    directory.links += add ? 1 : -1;
    return 0;
}

long Mutator::create(Inode& parent, const char* name, uint16_t mode, uint32_t uid, uint32_t gid,
                     Timestamp now, Inode& output, const char* target, unsigned umask,
                     Volume::Vacancy vacancy) {
    if (auto error = failure())
        return error;
    if (!mounted_ || active_ || uid == UINT32_MAX || gid == UINT32_MAX)
        return -TU_EINVAL;
    const auto name_length = name_size(name);
    if (name_length < 0)
        return name_length;
    const auto type = mode & TU_S_IFMT;
    if (type != TU_S_IFREG && type != TU_S_IFDIR && type != TU_S_IFLNK && type != TU_S_IFIFO &&
        type != TU_S_IFSOCK)
        return -TU_ENOTSUP;
    size_t length = 0;
    if (type == TU_S_IFLNK) {
        if (!target)
            return -TU_EINVAL;
        // Linux ext2 requires the target and its terminating NUL to fit one
        // filesystem block, regardless of the VFS pathname input limit.
        while (target[length])
            if (++length >= volume_.block_bytes_)
                return -TU_ENAMETOOLONG;
        if (!length)
            return -TU_ENOENT;
    }
    Edit edit(*this);
    Inode directory = parent, node;
    node.mode = mode;
    // Linux EXT4_FL_INHERITED and EXT4_REG_FLMASK: +S applies to
    // ordinary files too, as does +j. Only subdirectories inherit +D.
    if (type == TU_S_IFREG || type == TU_S_IFDIR)
        node.flags = parent.flags & (Inode::advisory_flags | TU_FS_SYNC_FL | TU_FS_JOURNAL_DATA_FL);
    if (type == TU_S_IFDIR)
        node.flags |= parent.flags & TU_FS_DIRSYNC_FL;
    node.uid = uid;
    node.gid = gid;
    node.links = type == TU_S_IFDIR ? 2 : 1;
    node.atime = node.mtime = node.ctime = now;
    if (auto error = allocate_inode(parent, name, unsigned(name_length), node))
        return error;
    if ((volume_.incompat_ & ext4::extents) &&
        (type == TU_S_IFREG || type == TU_S_IFDIR ||
         (type == TU_S_IFLNK && length >= sizeof(node.inline_link)))) {
        node.flags |= ext4::extent_inode;
        auto* root = reinterpret_cast<uint8_t*>(node.blocks);
        p16(root, ext4::extent_magic);
        p16(root + 4, 4);
    }
    if (type == TU_S_IFDIR) {
        uint64_t block;
        if (auto error = ensure(node, 0, block, true))
            return error;
        uint8_t dots[24]{};
        p32(dots, node.number);
        p16(dots + 4, 12);
        p16(dots + 6, 1);
        dots[8] = '.';
        p32(dots + 12, parent.number);
        p16(dots + 16, volume_.leaf_bytes() - 12);
        p16(dots + 18, 2);
        dots[20] = dots[21] = '.';
        if (volume_.incompat_ & 2)
            dots[7] = dots[19] = 2;
        if (auto error = directory_patch(node, block, 0, 0, dots, sizeof(dots)))
            return error;
        node.size = volume_.block_bytes_;
        if (auto e = change_subdirectories(directory, true))
            return e;
    } else if (type == TU_S_IFLNK) {
        node.size = length;
        node.fast_link = length < sizeof(node.inline_link);
        if (node.fast_link)
            for (size_t i = 0; i < length; ++i)
                node.inline_link[i] = target[i];
        else {
            uint64_t block;
            if (auto error = ensure(node, 0, block, true))
                return error;
            if (auto error = patch(uint64_t(block) * volume_.block_bytes_, target, length))
                return error;
        }
    }
    if (type != TU_S_IFLNK) {
        if (parent.defaults.count) {
            node.access = parent.defaults;
            if (auto error = node.access.inherit(mode))
                return error;
            node.mode = uint16_t(node.access.mode(node.mode));
            if (node.access.count == 3)
                node.access = {};
            if (type == TU_S_IFDIR)
                node.defaults = parent.defaults;
            if (auto error = store_attributes(node, {.acl = true}))
                return error;
        } else
            node.mode &= ~(umask & 0777);
    }
    if (auto error = add_entry(directory, name, node, NameState::check, vacancy))
        return error;
    directory.mtime = directory.ctime = now;
    if (auto error = store(node))
        return error;
    if (auto error = store(directory))
        return error;
    if (auto error = commit(true, parent.directory_sync()))
        return error;
    parent = directory;
    output = node;
    return 0;
}

long Mutator::link(Inode& parent, const char* name, Inode& original, Timestamp now) {
    if (auto error = failure())
        return error;
    if (!mounted_ || active_)
        return -TU_EINVAL;
    if ((original.mode & TU_S_IFMT) == TU_S_IFDIR)
        return -TU_EPERM;
    if (!original.links || original.links >= volume_.link_limit())
        return -TU_EMLINK;
    if (auto error = original.may_change())
        return error;
    Edit edit(*this);
    Inode directory = parent, node = original;
    if (auto error = add_entry(directory, name, node))
        return error;
    ++node.links;
    node.ctime = directory.mtime = directory.ctime = now;
    if (auto error = store(node))
        return error;
    if (auto error = store(directory))
        return error;
    if (auto error = commit(true, parent.directory_sync()))
        return error;
    parent = directory;
    original = node;
    return 0;
}

long Mutator::unlink(Inode& parent, const char* name, Inode& original, bool directory,
                     Timestamp now, bool* retired) {
    if (retired)
        *retired = false;
    if (auto error = failure())
        return error;
    if (!mounted_ || active_)
        return -TU_EINVAL;
    if (auto e = name_size(name); e < 0)
        return e;
    const bool is_dir = (original.mode & TU_S_IFMT) == TU_S_IFDIR;
    if (directory != is_dir)
        return directory ? -TU_ENOTDIR : -TU_EISDIR;
    if (!volume_.ordinary_inode(original.number) || !original.links)
        return -TU_EPERM;
    if (auto error = parent.may_change())
        return error;
    if (auto error = original.may_change())
        return error;
    if (is_dir)
        if (auto error = directory_empty(original))
            return error;
    Volume::DirectoryMatch match;
    Inode found;
    if (auto error = resolve_entry(parent, name, match, found))
        return error;
    if (found.number != original.number || found.generation != original.generation)
        return -TU_EIO;
    Edit edit(*this);
    Inode p = parent, node = original;
    if (auto error = remove_entry(p, match))
        return error;
    if (is_dir) {
        if (node.links != 2 && !(node.links == 1 && volume_.uncounted(node)))
            return -TU_EIO;
        if (auto e = change_subdirectories(p, false))
            return e;
        node.links = 0;
    } else
        --node.links;
    node.ctime = p.mtime = p.ctime = now;
    // With no external layout or attribute blocks there is nothing to
    // truncate and no page-to-block ownership to transfer. The bitmap
    // and removal fit in this edit. JBD2 makes the pair indivisible.
    const bool release = retired && !node.links && volume_.journaled() &&
                         (node.mode & TU_S_IFMT) == TU_S_IFREG && !node.sectors && !found.sectors &&
                         !node.xattr && !found.xattr;
    if (release) {
        if (auto e = release_inode(node, now))
            return e;
    } else {
        if (!node.links)
            if (auto e = orphan(node, true))
                return e;
        if (auto error = store(node))
            return error;
    }
    if (auto error = store(p))
        return error;
    if (auto error = commit(true, parent.directory_sync()))
        return error;
    if (retired)
        *retired = release;
    parent = p;
    original = node;
    return 0;
}

long Mutator::rename(Inode& from, const char* old_name, Inode& to, const char* new_name,
                     Inode& original, Inode& replaced, Timestamp now, Volume::Vacancy vacancy) {
    if (auto error = failure())
        return error;
    if (!mounted_ || active_)
        return -TU_EINVAL;
    if (auto e = name_size(old_name); e < 0)
        return e;
    if (auto e = name_size(new_name); e < 0)
        return e;
    const bool same = from.number == to.number;
    Volume::DirectoryMatch old_entry, new_entry;
    Inode node;
    if (auto error = resolve_entry(from, old_name, old_entry, node))
        return error;
    if (node.number != original.number || node.generation != original.generation)
        return -TU_ENOENT;
    // A rename preserves the allocator's private window for this inode.
    node.allocation_group = original.allocation_group;
    node.allocation_next = original.allocation_next;
    node.allocation_end = original.allocation_end;
    Inode victim;
    const auto found =
        vacancy.available() ? -TU_ENOENT : resolve_entry(to, new_name, new_entry, victim);
    if (found && found != -TU_ENOENT)
        return found;
    if (!found && node.number == victim.number) {
        replaced = {};
        return 0;
    }
    if (auto error = node.may_change())
        return error;
    if (auto error = from.may_change())
        return error;
    if (auto error = to.may_change(found == -TU_ENOENT))
        return error;
    if (auto error = victim.may_change())
        return error;
    const bool directory = (node.mode & TU_S_IFMT) == TU_S_IFDIR;
    if (!found) {
        const bool victim_directory = (victim.mode & TU_S_IFMT) == TU_S_IFDIR;
        if (directory != victim_directory)
            return directory ? -TU_ENOTDIR : -TU_EISDIR;
        if (directory)
            if (auto error = directory_empty(victim))
                return error;
    }
    if (directory) {
        Inode ancestor = to;
        for (unsigned i = 0;; ++i) {
            if (ancestor.number == node.number)
                return -TU_EINVAL;
            if (ancestor.number == 2)
                break;
            if (i == volume_.inodes_)
                return -TU_ELOOP;
            Inode parent;
            if (auto error = volume_.lookup(ancestor, "..", parent))
                return error;
            if ((parent.mode & TU_S_IFMT) != TU_S_IFDIR || parent.number == ancestor.number)
                return -TU_EIO;
            ancestor = parent;
        }
    }
    Edit edit(*this);
    Inode source = from, destination = to;
    auto& target = same ? source : destination;
    if (!found) {
        if (auto error = remove_entry(target, new_entry))
            return error;
        if (directory) {
            if (victim.links != 2 && !(victim.links == 1 && volume_.uncounted(victim)))
                return -TU_EIO;
            if (auto e = change_subdirectories(target, false))
                return e;
            victim.links = 0;
        } else {
            if (!victim.links)
                return -TU_EIO;
            --victim.links;
        }
        victim.ctime = now;
        if (!victim.links)
            if (auto e = orphan(victim, true))
                return e;
        if (auto error = store(victim))
            return error;
    }
    if (auto error = remove_entry(source, old_entry))
        return error;
    if (auto error = add_entry(target, new_name, node, NameState::absent, vacancy))
        return error;
    if (directory && !same) {
        if (auto e = change_subdirectories(source, false))
            return e;
        if (auto e = change_subdirectories(target, true))
            return e;
        Volume::DirectoryMatch parent_entry;
        Inode parent;
        if (auto error = resolve_entry(node, "..", parent_entry, parent))
            return error;
        if (parent.number != source.number)
            return -TU_EIO;
        const auto dotdot = parent_entry.offset;
        uint64_t block;
        if (auto error = volume_.map(node, dotdot / volume_.block_bytes_, block))
            return error;
        uint8_t raw[4];
        p32(raw, target.number);
        if (auto error = directory_patch(node, block, node.flags & htree::indexed ? 32 : 0,
                                         dotdot % volume_.block_bytes_, raw, 4))
            return error;
    }
    source.mtime = source.ctime = target.mtime = target.ctime = node.ctime = now;
    if (auto error = store(source))
        return error;
    if (!same)
        if (auto error = store(target))
            return error;
    if (auto error = store(node))
        return error;
    if (auto error = commit(true, from.directory_sync() || to.directory_sync()))
        return error;
    from = source;
    to = target;
    original = node;
    replaced = victim;
    return 0;
}

long Mutator::release_attribute(uint64_t block) {
    if (!block)
        return 0;
    if (auto error = volume_.allocated(block))
        return error;
    uint8_t* data;
    if (auto error = stage(block, data))
        return error;
    const auto count = u32(data + 4);
    if (u32(data) != 0xea020000 || !count || count > 1024)
        return -TU_EIO;
    if (count == 1)
        return free_block(block);
    if (auto e = stage(block, data, true))
        return e;
    p32(data + 4, count - 1);
    if (volume_.checksums_.enabled)
        p32(data + 16, volume_.checksums_.attribute(block, data, volume_.block_bytes_));
    return 0;
}

// The caller holds final ownership and has retired all allocation and
// attribute references. Keep the generation until this number is reused.
long Mutator::release_inode(const Inode& node, Timestamp now) {
    const auto group = (node.number - 1) / volume_.inodes_per_group_;
    const auto bit = (node.number - 1) % volume_.inodes_per_group_;
    const auto& g = volume_.groups_[group];
    volume_.work_->reservations[group].inode_hint = bit;
    const auto bitmap = uint64_t(g.inode_bitmap) * volume_.block_bytes_ + bit / 8;
    uint8_t value;
    if (read(bitmap, &value, 1) || !(value & (1u << (bit % 8))))
        return -TU_EIO;
    value &= ~(1u << (bit % 8));
    if (auto error = patch(bitmap, &value, 1))
        return error;
    if (auto error = counts(group, 0, 1, (node.mode & TU_S_IFMT) == TU_S_IFDIR ? -1 : 0))
        return error;
    const auto at = uint64_t(g.table) * volume_.block_bytes_ + uint64_t(bit) * volume_.inode_bytes_;
    auto* raw = work_->publish_buffer;
    if (read(at, raw, volume_.inode_bytes_))
        return -TU_EIO;
    const auto generation = u32(raw + 100);
    __builtin_memset(raw, 0, volume_.inode_bytes_);
    // i_dtime doubles as an orphan-list link. A freshly cleared
    // record needs no timestamp if the RTC is so early that fsck
    // would interpret it as a pointer to another inode.
    p32(raw + 20,
        now.seconds < volume_.inodes_ || now.seconds > UINT32_MAX ? 0 : uint32_t(now.seconds));
    p32(raw + 100, generation);
    volume_.checksums_.seal_inode(node.number, raw, volume_.inode_bytes_);
    if (auto error = patch(at, raw, volume_.inode_bytes_))
        return error;
    return 0;
}

long Mutator::drop(Inode& original, Timestamp now, unsigned reclaim_blocks) {
#if !__STDC_HOSTED__
    storage_profile::Scope profile(storage_profile::Phase::ext2_drop);
#endif
    if (!reclaim_blocks || reclaim_blocks > 4096)
        return -TU_EINVAL;
    if (auto error = failure())
        return error;
    if (!mounted_ || active_ || original.links || !volume_.ordinary_inode(original.number))
        return -TU_EINVAL;
    uint64_t cursor = UINT64_MAX;
    bool again;
    const uint64_t n = volume_.block_bytes_ / 4;
    do {
        Edit edit(*this);
        Inode node = original;
        again = false;
        if (node.flags & ext4::extent_inode) {
            if (auto e = extent_trim(node, 0, again, reclaim_blocks))
                return e;
        } else if (!node.fast_link) {
            uint64_t bases[15];
            for (unsigned i = 0; i < 12; ++i)
                bases[i] = i;
            bases[12] = 12;
            bases[13] = 12 + n;
            bases[14] = 12 + n + n * n;
            for (unsigned i = 15; i--;)
                if (auto error = trim(node, node.blocks[i], i < 12 ? 0 : i - 11, bases[i], 0, again,
                                      reclaim_blocks, cursor))
                    return error;
        }
        if (again) {
            if (auto error = store(node))
                return error;
        } else {
            if (auto e = orphan(node, false))
                return e;
            if (auto error = release_attribute(node.xattr))
                return error;
            if (auto error = release_inode(node, now))
                return error;
        }
        if (auto error = commit())
            return error;
        original = node;
        if (writer_.checkpoint)
            writer_.checkpoint(writer_.context);
    } while (again);
    original = {};
    return 0;
}

long Mutator::user_attribute(Inode& original, const vfs::UserAttribute& request, Timestamp now) {
    if (auto error = failure())
        return error;
    if (!mounted_ || active_ || !request.changes() || !request.name || !request.length ||
        request.length > TU_XATTR_NAME_MAX - request.prefix_bytes ||
        request.size > TU_XATTR_SIZE_MAX || (request.size && !request.buffer))
        return -TU_EINVAL;
    const auto type = original.mode & TU_S_IFMT;
    if (type != TU_S_IFDIR && type != TU_S_IFREG)
        return -TU_ENOTSUP;
    if (auto error = original.may_change())
        return error;

    Edit edit(*this);
    Inode node = original;
    node.ctime = now;
    if (auto error = store_attributes(node, {.user = &request}))
        return error;
    if (auto error = store(node))
        return error;
    if (auto error = commit(true, node.synchronous()))
        return error;
    original = node;
    return 0;
}

long Mutator::acl(Inode& original, bool defaults, const security::PosixAcl& acl, Timestamp now) {
    if (auto error = failure())
        return error;
    if (!mounted_ || active_ || !acl.valid())
        return -TU_EINVAL;
    if ((original.mode & TU_S_IFMT) == TU_S_IFLNK ||
        (defaults && (original.mode & TU_S_IFMT) != TU_S_IFDIR))
        return -TU_ENOTSUP;
    if (auto error = original.may_change())
        return error;
    Edit edit(*this);
    Inode node = original;
    if (defaults)
        node.defaults = acl;
    else {
        node.mode = uint16_t(acl.mode(node.mode));
        node.access = acl;
        if (node.access.count == 3)
            node.access = {};
    }
    node.ctime = now;
    if (auto error = store_attributes(node, {.acl = true}))
        return error;
    if (auto error = store(node))
        return error;
    if (auto error = commit(true, node.synchronous()))
        return error;
    original = node;
    return 0;
}

long Mutator::file_flags(Inode& original, uint32_t flags, Timestamp now) {
    if (auto error = failure())
        return error;
    if (!mounted_ || active_ || !original.links)
        return -TU_EINVAL;
    // chattr may omit e/I when replacing the whole set. Only the layout
    // code can enable or disable these bits. Never turn a flag operation
    // into a conversion of the inode's block or directory representation.
    const auto writable = Inode::ordinary_flags | (journal_.active() ? Inode::data_policy : 0u);
    if ((flags & Inode::directory_flags) && (original.mode & TU_S_IFMT) != TU_S_IFDIR)
        return -TU_EINVAL;
    if ((original.flags & ~(writable | Inode::layout_flags)) ||
        (flags & ~(writable | (original.flags & Inode::layout_flags))))
        return -TU_ENOTSUP;
    flags = (flags & writable) | (original.flags & Inode::layout_flags);
    if (flags == original.flags)
        return 0;
    if ((flags & original.flags) & TU_FS_IMMUTABLE_FL)
        return -TU_EPERM;

    // Linux ext4_change_inode_journal_flag also drains the old data
    // mode before switching. No old PTE or data snapshot may survive
    // into a new writeback policy. The VFS holds exclusive admission.
    const bool transition = (flags ^ original.flags) & TU_FS_JOURNAL_DATA_FL;
    if (transition) {
        if (auto e = sync())
            return e;
        if (auto e = checkpoint())
            return e;
    }
    Edit edit(*this);
    Inode node = original;
    node.flags = flags;
    node.ctime = now;
    if (auto e = store(node))
        return e;
    if (auto e = commit(true, transition || original.synchronous() || node.synchronous()))
        return e;
    original = node;
    return 0;
}

// Equivalent boundary to Linux file_remove_privs() and cap_inode_killpriv().
// A later edit can overwrite data in place, even before its own transaction
// commits. Recovery must see the drop before it can expose any such bytes.
long Mutator::strip_privileges(Inode& original, Timestamp now) {
    if (!(original.mode & 06000u) && !original.file_capability)
        return 0;
    Edit edit(*this);
    Inode node = original;
    node.mode &= ~06000u;
    node.ctime = now;
    if (node.file_capability)
        if (auto e = store_attributes(node, {.drop_capability = true}))
            return e;
    if (auto e = store(node))
        return e;
    if (auto e = commit(true, true))
        return e;
    original = node;
    return 0;
}

long Mutator::metadata(Inode& original, uint16_t mode, uint32_t uid, uint32_t gid, Timestamp atime,
                       Timestamp mtime, Timestamp now, bool chown) {
    if (auto error = failure())
        return error;
    if (!mounted_ || active_ || uid == UINT32_MAX || gid == UINT32_MAX ||
        (mode & TU_S_IFMT) != (original.mode & TU_S_IFMT))
        return -TU_EINVAL;
    if (auto error = original.may_change())
        return error;
    Edit edit(*this);
    Inode node = original;
    node.mode = mode;
    const bool acl = node.access.count && !node.access.matches_mode(mode);
    const bool drop = node.file_capability && (node.mode & TU_S_IFMT) == TU_S_IFREG &&
                      (chown || node.uid != uid || node.gid != gid);
    if (acl)
        if (auto error = node.access.chmod(mode))
            return error;
    if (acl || drop)
        if (auto error = store_attributes(node, {.acl = acl, .drop_capability = drop}))
            return error;
    node.uid = uid;
    node.gid = gid;
    node.atime = atime;
    node.mtime = mtime;
    node.ctime = now;
    if (auto error = store(node))
        return error;
    // Once a write can replace existing data in place, recovery must never
    // expose that data with the previous executable's set-ID privileges.
    const bool strip =
        (node.mode & TU_S_IFMT) == TU_S_IFREG && (drop || (original.mode & ~mode & 06000u));
    if (auto error = commit(true, strip || node.synchronous()))
        return error;
    original = node;
    return 0;
}
}
