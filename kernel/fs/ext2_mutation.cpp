#if !__STDC_HOSTED__
#include <kernel/storage_profile.hpp>
#endif
#include <kernel/ext2_mutation.hpp>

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
        m_.volume_.staged_indexes_ = m_.work_->validated;
        // Borrowed scratch may contain another edit's proofs. Clear once here;
        // later mutations need another clear only after a new proof is published.
        m_.volume_.staged_indexes_live_ = true;
        m_.volume_.invalidate_indexes();
        m_.volume_.metadata_context_ = &m_;
        m_.volume_.metadata_ = [](void* p, uint32_t block, const uint8_t*& out) -> long {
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
        m_.active_ = true;
        m_.work_->used = 0;
        m_.work_->replacement_count = 0;
        m_.work_->replacement_prepared = false;
        for (auto& ref : m_.work_->metadata)
            ref = {};
        m_.work_->metadata_next = 0;
        for (auto& slot : m_.work_->page_index)
            slot = 0;
        m_.work_->retired_count = m_.work_->retired_blocks = 0;
        m_.block_delta_ = m_.inode_delta_ = 0;
        m_.reserved_allocation_ = false;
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
                                    __ATOMIC_ACQUIRE))
        writer_.poison(writer_.context, code);
    return failure();
}

long Mutator::session(Mutator& destination, Writer writer, MutationWorkspace& scratch,
                      Concurrency concurrency) {
    if (!mounted_ || active_ || parent_ || destination.mounted_ || destination.work_ || failure() ||
        !concurrency.group || !concurrency.reserve_counts || !concurrency.publish_counts ||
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

unsigned Mutator::shared_record(uint32_t block) const {
    const auto first = volume_.first_ + 1;
    if (block >= first && block - first < volume_.descriptor_blocks())
        return 32;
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
    const auto descriptors = uint64_t(volume_.first_ + 1) * volume_.block_bytes_;
    const auto descriptor_end = descriptors + uint64_t(volume_.group_count_) * 32;
    if (offset >= descriptors && offset < descriptor_end) {
        const auto end = offset + bytes < descriptor_end ? offset + bytes : descriptor_end;
        for (auto group = unsigned((offset - descriptors) / 32);
             group <= (end - 1 - descriptors) / 32; ++group) {
            if (auto error = concurrent_.group(concurrent_.context, group))
                return error;
            if (!active_)
                continue;
            // A neighbouring descriptor may have staged the block before this
            // lease was acquired. Rebase this record before applying our delta.
            const auto record = descriptors + uint64_t(group) * 32;
            const auto index = staged(uint32_t(record / volume_.block_bytes_));
            if (index >= 0) {
                auto& page = work_->pages[index];
                const auto within = record % volume_.block_bytes_;
                const auto local = within / 32;
                auto& seen = page.descriptor_seen[local / 64];
                const auto bit = uint64_t(1) << (local % 64);
                if (seen & bit)
                    continue;
                if (!writer_.reader.read(writer_.reader.context, record, page.data + within, 32))
                    return -TU_EIO;
                __builtin_memcpy(page.original + within, page.data + within, 32);
                seen |= bit;
            }
        }
        return 0;
    }
    if (offset < descriptors)
        return 0;
    const auto first = offset / volume_.block_bytes_;
    const auto last = (offset + bytes - 1) / volume_.block_bytes_;
    for (auto block = first; block <= last; ++block) {
        // The caller holds the inode lease before touching its table record.
        // Different inode records in this block publish independently.
        if (shared_record(uint32_t(block)))
            continue;
        const auto group = unsigned((block - volume_.first_) / volume_.per_group_);
        if (auto error = concurrent_.group(concurrent_.context, group))
            return error;
    }
    return 0;
}

long Mutator::read(uint64_t offset, void* output, size_t count) const {
    if (auto error = admission(offset, count))
        return error;
    if (!active_)
        return writer_.reader.read(writer_.reader.context, offset, output, count) ? 0 : -TU_EIO;
    auto* out = static_cast<uint8_t*>(output);
    const auto block_bytes = volume_.block_bytes_;
    while (count) {
        const auto within = offset % block_bytes;
        const auto amount = count < block_bytes - within ? count : block_bytes - within;
        const uint8_t* staged = nullptr;
        const auto index = this->staged(uint32_t(offset / block_bytes));
        if (index >= 0)
            staged = work_->pages[index].data;
        if (staged) {
            __builtin_memcpy(out, staged + within, amount);
        } else if (!writer_.reader.read(writer_.reader.context, offset, out, amount))
            return -TU_EIO;
        offset += amount;
        out += amount;
        count -= amount;
    }
    return 0;
}

int Mutator::staged(uint32_t block) const {
    unsigned slot = (block * 2654435761u) & 127;
    while (const auto entry = work_->page_index[slot]) {
        if (work_->pages[entry - 1].block == block)
            return entry - 1;
        slot = (slot + 1) & 127;
    }
    return -1;
}

long Mutator::stage(uint32_t block, uint8_t*& output, bool dirty, bool initialize, bool replace) {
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
        output = page.data;
        return 0;
    }
    if (work_->used == MutationWorkspace::capacity)
        return -TU_E2BIG;
    auto& page = work_->pages[work_->used];
    const auto descriptor_first = volume_.first_ + 1;
    const auto descriptor_blocks = volume_.descriptor_blocks();
    if (block < descriptor_first || block - descriptor_first >= descriptor_blocks)
        if (auto error = admission(uint64_t(block) * volume_.block_bytes_, volume_.block_bytes_))
            return error;
    if (replace && shared_record(block))
        return -TU_EIO; // Full data replacement must never bypass packed metadata preservation.
    if (!initialize && !replace &&
        !writer_.reader.read(writer_.reader.context, uint64_t(block) * volume_.block_bytes_,
                             page.data, volume_.block_bytes_))
        return -TU_EIO;
    if (!initialize && !replace && shared_record(block))
        for (unsigned i = 0; i < volume_.block_bytes_; ++i)
            page.original[i] = page.data[i];
    page.block = block;
    page.dirty = dirty;
    page.fresh = initialize;
    page.logical = UINT64_MAX;
    for (auto& word : page.descriptor_seen)
        word = 0;
    unsigned slot = (block * 2654435761u) & 127;
    while (work_->page_index[slot])
        slot = (slot + 1) & 127;
    work_->page_index[slot] = ++work_->used;
    output = page.data;
    return 0;
}

long Mutator::patch(uint64_t offset, const void* input, size_t count) {
    if (auto error = admission(offset, count))
        return error;
    if (offset > volume_.bytes_ || count > volume_.bytes_ - offset)
        return -TU_EIO;
    const auto* source = static_cast<const uint8_t*>(input);
    while (count) {
        uint8_t* data;
        const auto block = uint32_t(offset / volume_.block_bytes_);
        if (auto error = stage(block, data, true))
            return error;
        const auto within = offset % volume_.block_bytes_;
        const auto amount =
            count < volume_.block_bytes_ - within ? count : volume_.block_bytes_ - within;
        if (concurrent_.group && shared_record(block) == 32) {
            // If stage() just sampled the block, the touched records already
            // had their leases. Future admissions must preserve their edits.
            auto& page = work_->pages[staged(block)];
            for (auto record = within / 32; record <= (within + amount - 1) / 32; ++record)
                page.descriptor_seen[record / 64] |= uint64_t(1) << (record % 64);
        }
        for (size_t i = 0; i < amount; ++i)
            data[within + i] = source[i];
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
            if (slot == 18)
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
            if (slot == 18)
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
        for (unsigned at = 0; at < 4096; at += volume_.block_bytes_) {
            uint32_t physical = work_->replacement_blocks[i][at / volume_.block_bytes_];
            if (!physical && at < replacement.valid)
                if (auto error =
                        volume_.map(node, (base + at) / volume_.block_bytes_, physical, &mapping))
                    return error;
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

long Mutator::commit(bool durable, bool synchronous) {
#if !__STDC_HOSTED__
    storage_profile::Scope profile(storage_profile::Phase::ext2_commit);
#endif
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
                        bool changed = false;
                        for (unsigned i = 0; i < record; ++i)
                            changed |= page.data[at + i] != page.original[at + i];
                        if (changed)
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

long Mutator::open(Writer writer, Workspace& geometry, MutationWorkspace& scratch) {
    if (mounted_ || work_)
        return -TU_EBUSY;
    if (!writer.write || !writer.sync || !writer.poison ||
        bool(writer.begin_edit) != bool(writer.end_edit))
        return -TU_EINVAL;
    if (auto error = volume_.open(writer.reader, geometry))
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
    // A successful open establishes a durable unclean epoch before any mutation.
    uint8_t state[2]{};
    if (auto error = writer_.write(writer_.context, 1024 + 58, state, sizeof(state)))
        return fail(error);
    if (auto error = writer_.sync(writer_.context))
        return fail(error);
    mounted_ = true;
    return 0;
}

long Mutator::sync() {
    if (auto error = failure())
        return error;
    if (!mounted_ || active_)
        return -TU_EINVAL;
    const auto through = dirty_epoch();
    const auto error = writer_.sync(writer_.context);
    if (!error)
        cleaned(through);
    return error && error != -TU_EAGAIN ? fail(error) : error;
}

long Mutator::close() {
    if (auto error = failure())
        return error;
    if (!mounted_)
        return 0;
    if (auto error = sync())
        return error;
    const uint8_t clean[2] = {1, 0};
    if (auto error = writer_.write(writer_.context, 1024 + 58, clean, sizeof(clean)))
        return fail(error);
    if (auto error = writer_.sync(writer_.context))
        return fail(error);
    mounted_ = false;
    return 0;
}

long Mutator::counts(uint32_t group, int blocks, int inodes, int directories) {
    if (concurrent_.group) {
        uint8_t descriptor[32];
        const auto where =
            uint64_t(volume_.first_ + 1) * volume_.block_bytes_ + uint64_t(group) * 32;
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
    const auto where = uint64_t(volume_.first_ + 1) * volume_.block_bytes_ + uint64_t(group) * 32;
    if (read(1024, super, sizeof(super)) || read(where, descriptor, sizeof(descriptor)))
        return -TU_EIO;
    uint32_t a, b, c, d, e;
    if (!adjusted(u32(super + 12), blocks, volume_.blocks_, a) ||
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
    return patch(where, descriptor, sizeof(descriptor));
}

long Mutator::allocate_block(uint32_t preferred, uint32_t& output, bool reserved) {
    unsigned count = 1;
    return allocate_run(preferred, output, count, reserved);
}

long Mutator::allocate_run(uint32_t preferred, uint32_t& output, unsigned& requested, bool reserved,
                           uint32_t owner, unsigned window_size, bool clear) {
    reserved_allocation_ |= reserved;
    uint8_t super[20];
    if (read(1024, super, sizeof(super)))
        return -TU_EIO;
    const auto floor = reserved ? 0 : u32(super + 8);
    const auto available = u32(super + 12);
    if (available <= floor)
        return -TU_ENOSPC;
    const auto wanted = requested < available - floor ? requested : available - floor;
    const auto starting = preferred == allocation_preferred_ ? allocation_group_ : preferred;
    for (unsigned n = 0; n < volume_.group_count_; ++n) {
        __atomic_add_fetch(&counters().allocation_groups, uint64_t(1), __ATOMIC_RELAXED);
        const auto group = (starting + n) % volume_.group_count_;
        uint8_t free_count[2];
        const auto descriptor =
            uint64_t(volume_.first_ + 1) * volume_.block_bytes_ + uint64_t(group) * 32;
        if (concurrent_.group) {
            if (!writer_.reader.read(writer_.reader.context, descriptor + 12, free_count, 2))
                return -TU_EIO;
            if (!u16(free_count))
                continue;
        }
        // Acquires the group lease before reading or changing its shared hints.
        if (auto error = read(descriptor + 12, free_count, 2))
            return error;
        if (!u16(free_count))
            continue;
        const auto start = volume_.first_ + uint64_t(group) * volume_.per_group_;
        const uint32_t limit = start + volume_.per_group_ < volume_.blocks_
                                   ? volume_.per_group_
                                   : volume_.blocks_ - start;
        uint8_t bits[4096];
        const auto& g = volume_.groups_[group];
        if (auto error =
                read(uint64_t(g.block_bitmap) * volume_.block_bytes_, bits, volume_.block_bytes_))
            return error;
        auto& windows = volume_.work_->reservations[group];
        auto* own = owner && window_size ? &windows.slots[owner % 8] : nullptr;
        uint32_t hint = windows.hint < limit ? windows.hint : 0;
        if (own && own->inode == owner && own->next < own->end && own->end <= limit)
            hint = own->next;
        auto protected_bit = [&](uint32_t bit) {
            for (const auto& w : windows.slots)
                if (w.inode && w.inode != owner && bit >= w.next && bit < w.end)
                    return true;
            return false;
        };
        auto usable = [&](uint32_t bit, bool honor_windows) {
            if (bits[bit / 8] & (1u << (bit % 8)))
                return false;
            if (honor_windows && protected_bit(bit))
                return false;
            const auto block = uint32_t(start + bit);
            for (unsigned i = 0; i < work_->retired_count; ++i)
                if (block >= work_->retired[i].first &&
                    block - work_->retired[i].first < work_->retired[i].count)
                    return false;
            return true;
        };
        // Advisory windows never cause ENOSPC: retry this group without them.
        for (unsigned pass = 0; pass < 2; ++pass) {
            for (uint32_t scan = 0; scan < limit;) {
                const auto bit_at = (hint + scan) % limit;
                const auto span = 8 - bit_at % 8 < limit - bit_at ? 8 - bit_at % 8 : limit - bit_at;
                const auto width = span < limit - scan ? span : limit - scan;
                const auto mask =
                    unsigned((~bits[bit_at / 8] >> (bit_at % 8)) & ((1u << width) - 1));
                __atomic_add_fetch(&counters().allocation_bits, uint64_t(width), __ATOMIC_RELAXED);
                scan += width;
                if (!mask)
                    continue;
                const uint32_t bit = bit_at + unsigned(__builtin_ctz(mask));
                if (!usable(bit, !pass && (!owner || window_size))) {
                    scan -= width - (bit - bit_at + 1);
                    continue;
                }
                unsigned count = 1;
                while (count < wanted && count < limit - bit &&
                       usable(bit + count, !pass && (!owner || window_size)))
                    ++count;
                // Validate every block before staging any bitmap/accounting change.
                for (unsigned i = 0; i < count; ++i) {
                    const auto block = uint32_t(start + bit + i);
                    if (block == volume_.resize_indirect_ || block < g.prefix_end ||
                        block == g.block_bitmap || block == g.inode_bitmap ||
                        (block >= g.table && block - g.table < volume_.table_blocks_))
                        return -TU_EIO;
                    bits[(bit + i) / 8] |= 1u << ((bit + i) % 8);
                }
                const auto first_byte = bit / 8, last_byte = (bit + count - 1) / 8;
                if (auto error = patch(uint64_t(g.block_bitmap) * volume_.block_bytes_ + first_byte,
                                       bits + first_byte, last_byte - first_byte + 1))
                    return error;
                if (auto error = counts(group, -int(count), 0))
                    return error;
                for (unsigned i = 0; i < count; ++i) {
                    uint8_t* data;
                    if (auto error = stage(uint32_t(start + bit + i), data, true, true))
                        return error;
                    if (clear)
                        __builtin_memset(data, 0, volume_.block_bytes_);
                }
                // These are only hints: failed preparations can advance/evict them.
                // The next attempt always validates the authoritative bitmap again.
                if (pass)
                    for (auto& w : windows.slots)
                        if (w.inode && bit < w.end && w.next < bit + count)
                            w = {};
                if (own) {
                    auto end = bit + count;
                    while (end < limit && end - bit < window_size && usable(end, true))
                        ++end;
                    *own = {owner, bit, bit + count, end};
                }
                allocation_group_ = group;
                allocation_preferred_ = preferred;
                windows.hint = bit + count < limit ? bit + count : 0;
                requested = count;
                output = uint32_t(start + bit);
                return 0;
            }
        }
    }
    return -TU_ENOSPC;
}

long Mutator::free_block(uint32_t block) {
    if (work_->retired_count == 64)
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
    volume_.work_->reservations[group].hint = bit;
    return counts(group, 1, 0);
}

long Mutator::store(const Inode& node) {
    if ((node.mode & TU_S_IFMT) == TU_S_IFDIR)
        volume_.invalidate_directory(node.number);
    const auto group = (node.number - 1) / volume_.inodes_per_group_;
    const auto local = (node.number - 1) % volume_.inodes_per_group_;
    const auto offset = uint64_t(volume_.groups_[group].table) * volume_.block_bytes_ +
                        uint64_t(local) * volume_.inode_bytes_;
    uint8_t data[256];
    if (read(offset, data, volume_.inode_bytes_))
        return -TU_EIO;
    p16(data, node.mode);
    p16(data + 2, node.uid);
    p16(data + 24, node.gid);
    p16(data + 120, node.uid >> 16);
    p16(data + 122, node.gid >> 16);
    p32(data + 4, uint32_t(node.size));
    p32(data + 108, (node.mode & TU_S_IFMT) == TU_S_IFREG ? uint32_t(node.size >> 32) : 0);
    p32(data + 8, node.atime);
    p32(data + 12, node.ctime);
    p32(data + 16, node.mtime);
    p16(data + 26, node.links);
    p32(data + 28, node.sectors);
    p32(data + 32, node.flags);
    p32(data + 104, node.xattr);
    if (node.fast_link) {
        for (unsigned i = 0; i < 60; ++i)
            data[40 + i] = uint8_t(node.inline_link[i]);
    } else
        for (unsigned i = 0; i < 15; ++i)
            p32(data + 40 + i * 4, node.blocks[i]);
    return patch(offset, data, volume_.inode_bytes_);
}

long Mutator::ensure(Inode& node, uint64_t logical, uint32_t& result, bool reserved,
                     uint32_t supplied) {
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
    uint32_t block = node.blocks[slot];
    uint64_t parent = 0;
    for (;;) {
        if (!block) {
            if (node.sectors > UINT32_MAX - volume_.block_bytes_ / 512)
                return -TU_EFBIG;
            if (!depth && supplied)
                block = supplied;
            else if (auto error = allocate_block(node.allocation_group == UINT32_MAX
                                                     ? (node.number - 1) / volume_.inodes_per_group_
                                                     : node.allocation_group,
                                                 block, reserved))
                return error;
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
                    uint32_t now, bool reserved, bool synchronous, unsigned reservation_blocks) {
    if (!source && bytes)
        return -TU_EINVAL;
    return edit_file(original, offset, source, bytes, now, reserved, synchronous, reservation_blocks);
}

long Mutator::reserve(Inode& original, uint64_t offset, size_t bytes, uint32_t now,
                      unsigned reservation_blocks) {
    return edit_file(original, offset, nullptr, bytes, now, false, false, reservation_blocks);
}

long Mutator::edit_file(Inode& original, uint64_t offset, const void* source, size_t bytes,
                        uint32_t now, bool reserved, bool synchronous, unsigned reservation_blocks) {
    if (auto error = failure())
        return error;
    if (!mounted_ || active_ || reservation_blocks > 256)
        return -TU_EINVAL;
    if ((original.mode & TU_S_IFMT) != TU_S_IFREG)
        return -TU_EINVAL;
    if (original.flags & ~0xc0u)
        return -TU_ENOTSUP;
    const auto max_size = volume_.max_file_size();
    if (bytes > 16 * volume_.block_bytes_ || offset > max_size || bytes > max_size - offset)
        return -TU_EFBIG;
    if (!bytes)
        return 0;
    if (source && (original.mode & 06000u))
        if (auto error = metadata(original, original.mode & ~06000u, original.uid, original.gid,
                                  original.atime, original.mtime, now))
            return error; // Publish privilege removal before any replacement file data.
    Edit edit(*this);
    Inode node = original;
    // An imported file's last allocated block may contain stale bytes after EOF.
    // Exposing a gap must zero those bytes as well as newly allocated blocks.
    if ((source ? offset : offset + bytes) > node.size && node.size % volume_.block_bytes_) {
        uint32_t tail;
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
    uint32_t physical, run_first = 0;
    unsigned run_left = 0;
    size_t done = 0;
    while (done < bytes) {
        const auto at = offset + done;
        const auto logical = at / volume_.block_bytes_;
        uint32_t mapped = 0;
        if (!run_left) {
            if (auto error = volume_.map(node, logical, mapped, &mapping))
                return error;
            if (!mapped) {
                unsigned holes = 1;
                const auto last = (offset + bytes - 1) / volume_.block_bytes_;
                while (logical + holes <= last) {
                    if (auto error = volume_.map(node, logical + holes, mapped, &mapping))
                        return error;
                    if (mapped)
                        break;
                    ++holes;
                }
                const auto group = node.allocation_group == UINT32_MAX ? inode_group(node.number)
                                                                       : node.allocation_group;
                if (auto error = allocate_run(
                        group, run_first, holes, reserved, node.number, reservation_blocks,
                        !source || offset % volume_.block_bytes_ || bytes % volume_.block_bytes_))
                    return error;
                mapped = 0;
                run_left = holes;
                node.allocation_group = (run_first - volume_.first_) / volume_.per_group_;
            }
        }
        const auto supplied = run_left ? run_first++ : 0;
        if (run_left)
            --run_left;
        if (mapped && !supplied)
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
            uint8_t* data;
            if (auto error = stage(physical, data, true, false, true))
                return error;
            __builtin_memcpy(data, static_cast<const uint8_t*>(source) + done, amount);
        } else if (auto error = patch(uint64_t(physical) * volume_.block_bytes_ + within,
                                      static_cast<const uint8_t*>(source) + done, amount))
            return error;
        work_->pages[staged(physical)].logical = logical;
        done += amount;
    }
    if (offset + bytes > node.size)
        node.size = offset + bytes;
    if (!source && node.size == original.size && node.sectors == original.sectors)
        return long(bytes);
    node.mode &= ~06000u;
    node.mtime = node.ctime = now;
    if (auto error = store(node))
        return error;
    if (auto error = prepare_file(node))
        return error;
    const bool durable = synchronous || node.size != original.size ||
                         node.sectors != original.sectors || (original.mode & 06000u);
    if (auto error = commit(durable, synchronous))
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

long Mutator::truncate(Inode& original, uint64_t size, uint32_t now, unsigned reclaim_blocks,
                       bool resident_boundary) {
    if (!reclaim_blocks || reclaim_blocks > 4096)
        return -TU_EINVAL;
    if (auto error = failure())
        return error;
    if (!mounted_ || active_ || (original.mode & TU_S_IFMT) != TU_S_IFREG)
        return -TU_EINVAL;
    if (original.flags & ~0xc0u)
        return -TU_ENOTSUP;
    const uint64_t n = volume_.block_bytes_ / 4;
    if (size > volume_.max_file_size())
        return -TU_EFBIG;
    uint64_t cursor = UINT64_MAX;
    bool again;
    do {
        Edit edit(*this);
        Inode node = original;
        again = false;
        if (size != node.size) {
            const auto tail_size = size < node.size ? size : node.size;
            const auto within = tail_size % volume_.block_bytes_;
            uint32_t block;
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
        uint64_t bases[15];
        for (unsigned i = 0; i < 12; ++i)
            bases[i] = i;
        bases[12] = 12;
        bases[13] = 12 + n;
        bases[14] = 12 + n + n * n;
        for (unsigned i = 15; i--;)
            if (auto error = trim(node, node.blocks[i], i < 12 ? 0 : i - 11, bases[i], keep, again,
                                  reclaim_blocks, cursor))
                return error;
        node.size = size;
        node.mode &= ~06000u;
        node.mtime = node.ctime = now;
        if (auto error = store(node))
            return error;
        const auto boundary = resident_boundary && size < original.size && size % 4096
                                  ? size / 4096 : UINT64_MAX;
        if (auto error = prepare_file(node, boundary))
            return error;
        if (auto error = commit())
            return error;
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

long Mutator::allocate_inode(const Inode& parent, Inode& node) {
    const auto preferred = (parent.number - 1) / volume_.inodes_per_group_;
    for (unsigned n = 0; n < volume_.group_count_; ++n) {
        __atomic_add_fetch(&counters().allocation_groups, uint64_t(1), __ATOMIC_RELAXED);
        const auto group = (preferred + n) % volume_.group_count_;
        const auto start = group * volume_.inodes_per_group_;
        const auto limit = start + volume_.inodes_per_group_ < volume_.inodes_
                               ? volume_.inodes_per_group_
                               : volume_.inodes_ - start;
        uint8_t bits[4096];
        const auto& g = volume_.groups_[group];
        if (read(uint64_t(g.inode_bitmap) * volume_.block_bytes_, bits, volume_.block_bytes_))
            return -TU_EIO;
        for (uint32_t bit = 0; bit < limit; ++bit) {
            const auto number = start + bit + 1;
            if (number < 11 || (bits[bit / 8] & (1u << (bit % 8))))
                continue;
            bits[bit / 8] |= 1u << (bit % 8);
            if (auto error = patch(uint64_t(g.inode_bitmap) * volume_.block_bytes_ + bit / 8,
                                   bits + bit / 8, 1))
                return error;
            if (auto error = counts(group, 0, -1, (node.mode & TU_S_IFMT) == TU_S_IFDIR ? 1 : 0))
                return error;
            const auto offset =
                uint64_t(g.table) * volume_.block_bytes_ + uint64_t(bit) * volume_.inode_bytes_;
            uint8_t raw[256];
            if (read(offset, raw, volume_.inode_bytes_))
                return -TU_EIO;
            const auto generation = u32(raw + 100);
            if (generation == UINT32_MAX)
                return -TU_EOVERFLOW;
            for (auto& byte : raw)
                byte = 0;
            p32(raw + 100, generation + 1);
            if (auto error = patch(offset, raw, volume_.inode_bytes_))
                return error;
            node.number = number;
            return 0;
        }
    }
    return -TU_ENOSPC;
}

long Mutator::entry_offset(const Inode& directory, const char* name, uint64_t& output) {
    if (directory.flags & htree::indexed) {
        Volume::DirectoryMatch match;
        Inode found;
        if (auto error = volume_.lookup_entry(directory, name, match))
            return error;
        if (auto error = volume_.load_entry(match, found))
            return error;
        output = match.offset;
        return 0;
    }
    uint64_t cursor = 0;
    while (cursor < directory.size) {
        uint8_t raw[8];
        if (auto error = volume_.read(directory, cursor, raw, 8))
            return error;
        const unsigned record = u16(raw + 4),
                       length = volume_.incompat_ & 2 ? raw[6] : u16(raw + 6);
        if (record < 8 || (record & 3) ||
            record > volume_.block_bytes_ - cursor % volume_.block_bytes_ ||
            record > directory.size - cursor || length > 255 || length > record - 8)
            return -TU_EIO;
        if (u32(raw)) {
            char candidate[256]{};
            if (auto error = volume_.read(directory, cursor + 8, candidate, length))
                return error;
            if (same_name(candidate, name)) {
                output = cursor;
                return 0;
            }
        }
        cursor += record;
    }
    return -TU_ENOENT;
}

long Mutator::add_entry(Inode& directory, const char* name, const Inode& node) {
    const auto length = name_size(name);
    if (length < 0)
        return length;
    if ((directory.mode & TU_S_IFMT) != TU_S_IFDIR)
        return -TU_ENOTDIR;
    if (directory.flags & ~(0xc0u | htree::indexed))
        return -TU_ENOTSUP;
    Inode existing;
    const auto found = volume_.lookup(directory, name, existing);
    if (!found)
        return -TU_EEXIST;
    if (found != -TU_ENOENT)
        return found;
    if (directory.flags & htree::indexed)
        return indexed_add(directory, name, node);
    const auto needed = (8 + unsigned(length) + 3) & ~3u;
    uint64_t slot = 0;
    unsigned span = 0;
    for (uint64_t cursor = 0; cursor < directory.size;) {
        uint8_t raw[8];
        if (auto error = volume_.read(directory, cursor, raw, 8))
            return error;
        const unsigned record = u16(raw + 4), size = volume_.incompat_ & 2 ? raw[6] : u16(raw + 6);
        if (record < 8 || (record & 3) ||
            record > volume_.block_bytes_ - cursor % volume_.block_bytes_ ||
            record > directory.size - cursor || size > 255 || size > record - 8)
            return -TU_EIO;
        const auto used = u32(raw) ? (8 + size + 3) & ~3u : 0;
        if (record - used >= needed) {
            slot = cursor + used;
            span = record - used;
            if (used) {
                uint32_t block;
                if (auto error = volume_.map(directory, cursor / volume_.block_bytes_, block))
                    return error;
                p16(raw + 4, used);
                if (auto error = patch(uint64_t(block) * volume_.block_bytes_ +
                                           cursor % volume_.block_bytes_ + 4,
                                       raw + 4, 2))
                    return error;
            }
            break;
        }
        cursor += record;
    }
    uint32_t block;
    if (!span) {
        if ((volume_.compat_ & 0x20) && directory.size == volume_.block_bytes_) {
            if (auto error = convert_index(directory))
                return error;
            return indexed_add(directory, name, node);
        }
        if (directory.size >= volume_.max_directory_size())
            return -TU_ENOSPC;
        slot = directory.size;
        span = volume_.block_bytes_;
        if (auto error = ensure(directory, slot / volume_.block_bytes_, block, true))
            return error;
        directory.size += volume_.block_bytes_;
    } else if (auto error = volume_.map(directory, slot / volume_.block_bytes_, block))
        return error;
    uint8_t raw[264]{};
    p32(raw, node.number);
    p16(raw + 4, span);
    p16(raw + 6, uint16_t(length));
    if (volume_.incompat_ & 2)
        raw[7] = uint8_t(file_type(node.mode));
    for (long i = 0; i < length; ++i)
        raw[8 + i] = uint8_t(name[i]);
    return patch(uint64_t(block) * volume_.block_bytes_ + slot % volume_.block_bytes_, raw, needed);
}

long Mutator::remove_entry(const Inode& directory, const char* name, uint32_t expected) {
    uint64_t offset;
    if (auto error = entry_offset(directory, name, offset))
        return error;
    uint8_t inode[4];
    if (auto error = volume_.read(directory, offset, inode, 4))
        return error;
    if (u32(inode) != expected)
        return -TU_EIO;
    uint32_t block;
    if (auto error = volume_.map(directory, offset / volume_.block_bytes_, block))
        return error;
    for (auto& b : inode)
        b = 0;
    return patch(uint64_t(block) * volume_.block_bytes_ + offset % volume_.block_bytes_, inode, 4);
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

long Mutator::create(Inode& parent, const char* name, uint16_t mode, uint32_t uid, uint32_t gid,
                     uint32_t now, Inode& output, const char* target, unsigned umask) {
    if (auto error = failure())
        return error;
    if (!mounted_ || active_ || uid == UINT32_MAX || gid == UINT32_MAX)
        return -TU_EINVAL;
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
    if (type == TU_S_IFDIR && parent.links == UINT16_MAX)
        return -TU_EMLINK;
    Edit edit(*this);
    Inode directory = parent, node;
    node.mode = mode;
    node.uid = uid;
    node.gid = gid;
    node.links = type == TU_S_IFDIR ? 2 : 1;
    node.atime = node.mtime = node.ctime = now;
    if (auto error = allocate_inode(parent, node))
        return error;
    if (type == TU_S_IFDIR) {
        uint32_t block;
        if (auto error = ensure(node, 0, block, true))
            return error;
        uint8_t dots[24]{};
        p32(dots, node.number);
        p16(dots + 4, 12);
        p16(dots + 6, 1);
        dots[8] = '.';
        p32(dots + 12, parent.number);
        p16(dots + 16, volume_.block_bytes_ - 12);
        p16(dots + 18, 2);
        dots[20] = dots[21] = '.';
        if (volume_.incompat_ & 2)
            dots[7] = dots[19] = 2;
        if (auto error = patch(uint64_t(block) * volume_.block_bytes_, dots, sizeof(dots)))
            return error;
        node.size = volume_.block_bytes_;
        ++directory.links;
    } else if (type == TU_S_IFLNK) {
        node.size = length;
        node.fast_link = length < sizeof(node.inline_link);
        if (node.fast_link)
            for (size_t i = 0; i < length; ++i)
                node.inline_link[i] = target[i];
        else {
            uint32_t block;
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
            if (auto error = store_acls(node))
                return error;
        } else
            node.mode &= ~(umask & 0777);
    }
    if (auto error = add_entry(directory, name, node))
        return error;
    directory.mtime = directory.ctime = now;
    if (auto error = store(node))
        return error;
    if (auto error = store(directory))
        return error;
    if (auto error = commit())
        return error;
    parent = directory;
    output = node;
    return 0;
}

long Mutator::link(Inode& parent, const char* name, Inode& original, uint32_t now) {
    if (auto error = failure())
        return error;
    if (!mounted_ || active_)
        return -TU_EINVAL;
    if ((original.mode & TU_S_IFMT) == TU_S_IFDIR)
        return -TU_EPERM;
    if (!original.links || original.links == UINT16_MAX)
        return -TU_EMLINK;
    if (original.flags & ~0xc0u)
        return -TU_ENOTSUP;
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
    if (auto error = commit())
        return error;
    parent = directory;
    original = node;
    return 0;
}

long Mutator::unlink(Inode& parent, const char* name, Inode& original, bool directory,
                     uint32_t now) {
    if (auto error = failure())
        return error;
    if (!mounted_ || active_)
        return -TU_EINVAL;
    if (name_size(name) < 0)
        return name_size(name);
    const bool is_dir = (original.mode & TU_S_IFMT) == TU_S_IFDIR;
    if (directory != is_dir)
        return directory ? -TU_ENOTDIR : -TU_EISDIR;
    if (original.number < 11 || !original.links ||
        (parent.flags | original.flags) & ~(0xc0u | htree::indexed))
        return -TU_EPERM;
    if (is_dir)
        if (auto error = directory_empty(original))
            return error;
    Edit edit(*this);
    Inode p = parent, node = original;
    if (auto error = remove_entry(p, name, node.number))
        return error;
    if (is_dir) {
        if (p.links < 3 || node.links != 2)
            return -TU_EIO;
        --p.links;
        node.links = 0;
    } else
        --node.links;
    node.ctime = p.mtime = p.ctime = now;
    if (auto error = store(node))
        return error;
    if (auto error = store(p))
        return error;
    if (auto error = commit())
        return error;
    parent = p;
    original = node;
    return 0;
}

long Mutator::rename(Inode& from, const char* old_name, Inode& to, const char* new_name,
                     Inode& original, Inode& replaced, uint32_t now) {
    if (auto error = failure())
        return error;
    if (!mounted_ || active_)
        return -TU_EINVAL;
    if (auto e = name_size(old_name); e < 0)
        return e;
    if (auto e = name_size(new_name); e < 0)
        return e;
    const bool same = from.number == to.number;
    Inode node;
    if (auto error = volume_.lookup(from, old_name, node))
        return error;
    if (node.number != original.number)
        return -TU_ENOENT;
    Inode victim;
    const auto found = volume_.lookup(to, new_name, victim);
    if (found && found != -TU_ENOENT)
        return found;
    if (!found && node.number == victim.number) {
        replaced = {};
        return 0;
    }
    if ((node.flags | from.flags | to.flags | victim.flags) & ~(0xc0u | htree::indexed))
        return -TU_ENOTSUP;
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
        if (auto error = remove_entry(target, new_name, victim.number))
            return error;
        if (directory) {
            if (target.links < 3 || victim.links != 2)
                return -TU_EIO;
            --target.links;
            victim.links = 0;
        } else {
            if (!victim.links)
                return -TU_EIO;
            --victim.links;
        }
        victim.ctime = now;
        if (auto error = store(victim))
            return error;
    }
    if (auto error = remove_entry(source, old_name, node.number))
        return error;
    if (auto error = add_entry(target, new_name, node))
        return error;
    if (directory && !same) {
        if (source.links < 3 || target.links == UINT16_MAX)
            return -TU_EMLINK;
        --source.links;
        ++target.links;
        uint64_t dotdot;
        if (auto error = entry_offset(node, "..", dotdot))
            return error;
        uint32_t block;
        if (auto error = volume_.map(node, dotdot / volume_.block_bytes_, block))
            return error;
        uint8_t raw[4];
        p32(raw, target.number);
        if (auto error = patch(
                uint64_t(block) * volume_.block_bytes_ + dotdot % volume_.block_bytes_, raw, 4))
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
    if (auto error = commit())
        return error;
    from = source;
    to = target;
    original = node;
    replaced = victim;
    return 0;
}

long Mutator::release_attribute(uint32_t block) {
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
    uint8_t raw[4];
    p32(raw, count - 1);
    return patch(uint64_t(block) * volume_.block_bytes_ + 4, raw, 4);
}

long Mutator::drop(Inode& original, uint32_t now, unsigned reclaim_blocks) {
    if (!reclaim_blocks || reclaim_blocks > 4096)
        return -TU_EINVAL;
    if (auto error = failure())
        return error;
    if (!mounted_ || active_ || original.links || original.number < 11)
        return -TU_EINVAL;
    uint64_t cursor = UINT64_MAX;
    bool again;
    const uint64_t n = volume_.block_bytes_ / 4;
    do {
        Edit edit(*this);
        Inode node = original;
        again = false;
        if (!node.fast_link) {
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
            if (auto error = release_attribute(node.xattr))
                return error;
            const auto group = (node.number - 1) / volume_.inodes_per_group_;
            const auto bit = (node.number - 1) % volume_.inodes_per_group_;
            const auto& g = volume_.groups_[group];
            const auto bitmap = uint64_t(g.inode_bitmap) * volume_.block_bytes_ + bit / 8;
            uint8_t value;
            if (read(bitmap, &value, 1) || !(value & (1u << (bit % 8))))
                return -TU_EIO;
            value &= ~(1u << (bit % 8));
            if (auto error = patch(bitmap, &value, 1))
                return error;
            if (auto error = counts(group, 0, 1, (node.mode & TU_S_IFMT) == TU_S_IFDIR ? -1 : 0))
                return error;
            const auto at =
                uint64_t(g.table) * volume_.block_bytes_ + uint64_t(bit) * volume_.inode_bytes_;
            uint8_t raw[256];
            if (read(at, raw, volume_.inode_bytes_))
                return -TU_EIO;
            const auto generation = u32(raw + 100);
            for (auto& byte : raw)
                byte = 0;
            p32(raw + 20, now);
            p32(raw + 100, generation);
            if (auto error = patch(at, raw, volume_.inode_bytes_))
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

// Rebuild only ACL attributes, preserving unrelated inline/external values.
// External blocks are sorted and hashed in the native ext2 representation;
// shared backing is copied before changing anything visible to another inode.
long Mutator::store_acls(Inode& node) {
    if (!(volume_.compat_ & 8))
        return -TU_ENOTSUP;
    const auto group = (node.number - 1) / volume_.inodes_per_group_;
    const auto local = (node.number - 1) % volume_.inodes_per_group_;
    const auto inode_offset = uint64_t(volume_.groups_[group].table) * volume_.block_bytes_ +
                              uint64_t(local) * volume_.inode_bytes_;
    uint8_t raw[256];
    if (read(inode_offset, raw, volume_.inode_bytes_))
        return -TU_EIO;
    if (volume_.inode_bytes_ > 128) {
        const unsigned start = 128 + u16(raw + 128);
        if (start + 4 <= volume_.inode_bytes_ && u32(raw + start) == 0xea020000) {
            unsigned cursor = start + 4, end = cursor;
            while (cursor + 4 <= volume_.inode_bytes_ && u32(raw + cursor)) {
                if (cursor + 16 > volume_.inode_bytes_)
                    return -TU_EIO;
                const unsigned length = (16 + unsigned(raw[cursor]) + 3) & ~3u;
                if (length > volume_.inode_bytes_ - cursor)
                    return -TU_EIO;
                if (raw[cursor + 1] != 2 && raw[cursor + 1] != 3) {
                    for (unsigned i = 0; i < length; ++i)
                        raw[end + i] = raw[cursor + i];
                    p32(raw + end + 12, 0); // Inline entry hashes are intentionally absent.
                    end += length;
                }
                cursor += length;
            }
            if (cursor + 4 > volume_.inode_bytes_)
                return -TU_EIO;
            for (unsigned i = end; i < cursor + 4; ++i)
                raw[i] = 0;
            if (auto error = patch(inode_offset, raw, volume_.inode_bytes_))
                return error;
        }
    }

    struct Attribute {
        const uint8_t* name;
        const uint8_t* value;
        unsigned length, size, index;
        const security::PosixAcl* acl = nullptr;
    } inline_attrs[2];
    struct Scratch {
        Attribute* data = nullptr;
        ~Scratch() { detail::deallocate(data); }
    } scratch;

    auto* attrs = inline_attrs;
    unsigned count = 0;
    auto* old = work_->attribute_old;
    auto* out = work_->attribute_new;
    uint32_t old_refs = 0;
    if (node.xattr) {
        if (auto error = volume_.allocated(node.xattr))
            return error;
        if (read(uint64_t(node.xattr) * volume_.block_bytes_, old, volume_.block_bytes_))
            return -TU_EIO;
        old_refs = u32(old + 4);
        if (u32(old) != 0xea020000 || !old_refs || old_refs > 1024 || u32(old + 8) != 1)
            return -TU_EIO;
        // The slot bound follows the ext2 entry header, external block
        // header and terminal word. Reserve two more records for new ACLs.
        const size_t slots = (volume_.block_bytes_ - 32 - 4) / 16 + 2;
        scratch.data = static_cast<Attribute*>(detail::allocate(slots * sizeof(Attribute),
                                                               alignof(Attribute)));
        if (!scratch.data)
            return -TU_ENOMEM;
        attrs = scratch.data;
        for (unsigned at = 32; at + 4 <= volume_.block_bytes_ && u32(old + at);) {
            if (at + 16 > volume_.block_bytes_)
                return -TU_EIO;
            const unsigned length = old[at], index = old[at + 1], position = u16(old + at + 2),
                           size = u32(old + at + 8);
            const unsigned next = at + ((16 + length + 3) & ~3u);
            if (next + 4 > volume_.block_bytes_ || position > volume_.block_bytes_ ||
                size > volume_.block_bytes_ - position || u32(old + at + 4))
                return -TU_EIO;
            if (index != 2 && index != 3)
                attrs[count++] = {old + at + 16, old + position, length, size, index};
            at = next;
        }
    }
    if (node.access.count) {
        const auto bytes = node.access.encode_ext2(nullptr, 0);
        if (bytes < 0)
            return bytes;
        attrs[count++] = {nullptr, nullptr, 0, unsigned(bytes), 2, &node.access};
    }
    if (node.defaults.count) {
        const auto bytes = node.defaults.encode_ext2(nullptr, 0);
        if (bytes < 0)
            return bytes;
        attrs[count++] = {nullptr, nullptr, 0, unsigned(bytes), 3, &node.defaults};
    }
    auto compare = [](const Attribute& a, const Attribute& b) {
        if (a.index != b.index)
            return a.index < b.index ? -1 : 1;
        if (a.length != b.length)
            return a.length < b.length ? -1 : 1;
        for (unsigned i = 0; i < a.length; ++i)
            if (a.name[i] != b.name[i])
                return a.name[i] < b.name[i] ? -1 : 1;
        return 0;
    };
    for (unsigned i = 1; i < count; ++i) {
        auto value = attrs[i];
        unsigned j = i;
        while (j && compare(value, attrs[j - 1]) < 0) {
            attrs[j] = attrs[j - 1];
            --j;
        }
        attrs[j] = value;
    }
    for (unsigned i = 1; i < count; ++i)
        if (!compare(attrs[i - 1], attrs[i]))
            return -TU_EIO;
    for (unsigned i = 0; i < volume_.block_bytes_; ++i)
        out[i] = 0;
    unsigned head = 32, tail = volume_.block_bytes_;
    uint32_t block_hash = 0;
    bool shareable = true;
    auto rotate = [](uint32_t value, unsigned shift) {
        return (value << shift) | (value >> (32 - shift));
    };
    for (unsigned i = 0; i < count; ++i) {
        const auto& a = attrs[i];
        const unsigned length = (16 + a.length + 3) & ~3u, padded = (a.size + 3) & ~3u;
        if (padded > tail || head + length + 4 > tail - padded)
            return -TU_ENOSPC;
        tail -= padded;
        out[head] = a.length;
        out[head + 1] = a.index;
        p16(out + head + 2, tail);
        p32(out + head + 8, a.size);
        uint32_t hash = 0;
        for (unsigned n = 0; n < a.length; ++n) {
            out[head + 16 + n] = a.name[n];
            hash = rotate(hash, 5) ^ uint32_t(int32_t(int8_t(a.name[n])));
        }
        if (a.acl) {
            if (const auto encoded = a.acl->encode_ext2(out + tail, a.size); encoded < 0)
                return encoded;
        } else {
            for (unsigned n = 0; n < a.size; ++n)
                out[tail + n] = a.value[n];
        }
        for (unsigned n = 0; n < padded; n += 4)
            hash = rotate(hash, 16) ^ u32(out + tail + n);
        p32(out + head + 12, hash);
        shareable &= hash != 0;
        block_hash = rotate(block_hash, 16) ^ hash;
        head += length;
    }
    const uint32_t previous = node.xattr;
    if (count) {
        p32(out, 0xea020000);
        p32(out + 4, 1);
        p32(out + 8, 1);
        p32(out + 12, shareable ? block_hash : 0);
        if (!previous || old_refs != 1) {
            if (auto error = allocate_block(group, node.xattr, true))
                return error;
            if (!previous) {
                if (node.sectors > UINT32_MAX - volume_.block_bytes_ / 512)
                    return -TU_EFBIG;
                node.sectors += volume_.block_bytes_ / 512;
            }
        }
        if (auto error =
                patch(uint64_t(node.xattr) * volume_.block_bytes_, out, volume_.block_bytes_))
            return error;
    } else {
        node.xattr = 0;
        if (previous) {
            if (node.sectors < volume_.block_bytes_ / 512)
                return -TU_EIO;
            node.sectors -= volume_.block_bytes_ / 512;
        }
    }
    if (previous && previous != node.xattr)
        if (auto error = release_attribute(previous))
            return error;
    return 0;
}

long Mutator::acl(Inode& original, bool defaults, const security::PosixAcl& acl, uint32_t now) {
    if (auto error = failure())
        return error;
    if (!mounted_ || active_ || !acl.valid())
        return -TU_EINVAL;
    if ((original.mode & TU_S_IFMT) == TU_S_IFLNK ||
        (defaults && (original.mode & TU_S_IFMT) != TU_S_IFDIR))
        return -TU_ENOTSUP;
    if (original.flags & ~(0xc0u | htree::indexed))
        return -TU_ENOTSUP;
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
    if (auto error = store_acls(node))
        return error;
    if (auto error = store(node))
        return error;
    if (auto error = commit())
        return error;
    original = node;
    return 0;
}

long Mutator::metadata(Inode& original, uint16_t mode, uint32_t uid, uint32_t gid, uint32_t atime,
                       uint32_t mtime, uint32_t now) {
    if (auto error = failure())
        return error;
    if (!mounted_ || active_ || uid == UINT32_MAX || gid == UINT32_MAX ||
        (mode & TU_S_IFMT) != (original.mode & TU_S_IFMT))
        return -TU_EINVAL;
    if (original.flags & ~(0xc0u | htree::indexed))
        return -TU_ENOTSUP;
    Edit edit(*this);
    Inode node = original;
    node.mode = mode;
    if (node.access.count && !node.access.matches_mode(mode)) {
        if (auto error = node.access.chmod(mode))
            return error;
        if (auto error = store_acls(node))
            return error;
    }
    node.uid = uid;
    node.gid = gid;
    node.atime = atime;
    node.mtime = mtime;
    node.ctime = now;
    if (auto error = store(node))
        return error;
    if (auto error = commit())
        return error;
    original = node;
    return 0;
}
}
