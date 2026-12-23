// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// JBD2 disk format and ordering reference: Linux v6.12 include/linux/jbd2.h,
// fs/jbd2/{journal,commit,recovery}.c and fs/ext4/{fast_commit.c,fast_commit.h}.
// JBD2 fields are big endian. Ext4 payloads and fast-commit TLVs are little endian.
#include <kernel/ext2_mutation.hpp>
#include <kernel/ext4_journal.hpp>
#include <kernel/block_device.hpp>
#include <kernel/memory.hpp>
#if !__STDC_HOSTED__
#include <kernel/frame_cache.hpp>
#include <kernel/storage_profile.hpp>
#include <kernel/tuning.hpp>
#endif

namespace kernel::ext4 {
using ext2::detail::allocate;
using ext2::detail::deallocate;

namespace {
constexpr uint32_t magic = 0xc03b3998, descriptor = 1, commit_record = 2, super_v2 = 4;
constexpr uint32_t v1 = 1; // Compatible transaction checksum feature.
constexpr uint32_t revoke = 1, tag64 = 2, async_commit = 4, v2 = 8, v3 = 16, fast_area = 32;
constexpr uint32_t known_incompat = revoke | tag64 | async_commit | v2 | v3 | fast_area;
constexpr unsigned escape = 1, same_uuid = 2, last_tag = 8;
constexpr unsigned super_size = 1024, super_sum = 252, crc32c = 4;

uint32_t be(const uint8_t* p) {
    return __builtin_bswap32(ext2::htree::u32(p));
}

void put_be(uint8_t* p, uint32_t value) {
    ext2::htree::p32(p, __builtin_bswap32(value));
}

void header(uint8_t* p, uint32_t kind, uint32_t seq) {
    put_be(p, magic);
    put_be(p + 4, kind);
    put_be(p + 8, seq);
}

// These images are wholly overwritten by put() before becoming visible.
// A heap prefix would turn a single page into a guarded multi-page mapping
// and require TLB shootdowns for every 4-KiB block of a journalled file.
uint8_t* allocate_image(unsigned bytes) {
#if !__STDC_HOSTED__
    if (bytes == memory::page_size) {
        const auto frame = memory::allocate_frame();
        return frame ? reinterpret_cast<uint8_t*>(memory::direct_base + frame) : nullptr;
    }
#endif
    return static_cast<uint8_t*>(allocate(bytes, 16));
}

void release_image(uint8_t* data, unsigned bytes) {
#if !__STDC_HOSTED__
    if (bytes == memory::page_size) {
        memory::release_frame(reinterpret_cast<uintptr_t>(data) - memory::direct_base);
        return;
    }
#else
    (void)bytes;
#endif
    deallocate(data);
}

constexpr unsigned tags_per_block(unsigned bytes) {
    // Header, first tag's UUID and descriptor checksum tail.
    return (bytes - 12 - 16 - 4) / 16;
}

size_t bucket(uint64_t block, size_t slots) {
    return ((block ^ (block >> 32)) * 2654435761u) & (slots - 1);
}
}

Journal::~Journal() {
    clear();
    deallocate(buckets_);
    deallocate(super_);
    deallocate(scratch_);
    deallocate(fast_);
    deallocate(batch_);
}

void Journal::clear() {
    while (first_) {
        auto* b = first_;
        first_ = b->next;
        buckets_[bucket(b->block, slots_)] = nullptr;
        deallocate(b->retired);
        release_image(b->bytes, size_);
        deallocate(b);
    }
    used_ = dirty_ = held_ = 0;
    dirty_head_ = dirty_tail_ = last_ = nullptr;
    fc_next_ = fc_first_;
    recycle_fast();
    while (spare_) {
        auto* b = spare_;
        spare_ = b->next;
        release_image(b->bytes, size_);
        deallocate(b);
    }
    available_ = 0;
    eligible_ = fast_ != nullptr;
    changed_ = contains_data_ = false;
}

Journal::Buffer* Journal::find(uint64_t block) const {
    if (used_)
        for (auto* b = buckets_[bucket(block, slots_)]; b; b = b->collision)
            if (b->block == block)
                return b;
    return nullptr;
}

const uint8_t* Journal::image(uint64_t block) const {
    auto* b = find(block);
    // A mapped page can have newer data than the journal snapshot. The canonical
    // cache always owns file reads. Byte-only transports use the snapshot.
    return b && !(b->data && options_.write_ranges) ? b->bytes : nullptr;
}

bool Journal::reused(uint64_t bitmap, unsigned bit, uint64_t block) const {
    auto* map = find(bitmap);
    return (map && map->retired && (map->retired[bit / 8] & (1u << (bit % 8)))) || find(block);
}

long Journal::prepare(unsigned count) {
    if (used_ + count > slots_) {
        size_t n = slots_ ? slots_ : 16;
        while (n < size_t(used_) + count)
            n *= 2;
        auto** table = static_cast<Buffer**>(allocate(n * sizeof(Buffer*), alignof(Buffer*)));
        if (!table)
            return -TU_ENOMEM;
        __builtin_memset(table, 0, n * sizeof(Buffer*));
        for (auto* b = first_; b; b = b->next) {
            auto& bin = table[bucket(b->block, n)];
            b->collision = bin;
            bin = b;
        }
        deallocate(buckets_);
        buckets_ = table;
        slots_ = n;
    }
    while (available_ < count) {
        auto* b = static_cast<Buffer*>(allocate(sizeof(Buffer), alignof(Buffer)));
        if (!b)
            return -TU_ENOMEM;
        b->bytes = allocate_image(size_);
        if (!b->bytes) {
            deallocate(b);
            return -TU_ENOMEM;
        }
        b->next = spare_;
        spare_ = b;
        ++available_;
    }
    return 0;
}

long Journal::reserve(unsigned count, bool fast_candidate) {
    if (failure_)
        return failure_;
    if (count > limit_)
        return -TU_E2BIG;
    // e2fsck 1.47 can reconstruct an FC range from a stale inode when
    // the inode's creation is still in the full log. Begin every FC chain
    // on a checkpointed base. Consecutive full transactions can still
    // share one checkpoint until the first candidate after a sync.
    if (fast_candidate && needs_fast_base())
        if (auto e = commit())
            return e;
    const auto room = limit_ - used_ - fc_pages_;
    if (count <= room && !prepare(count)) {
        // A continuation costs at most one extra image per edit. It is
        // optional: allocation pressure selects the prepaid full log.
        if (fast_candidate && eligible_ && fc_used_ && room > count && available_ == count)
            (void)prepare(count + 1);
        return 0;
    }
    if (auto error = commit())
        return error;
    return prepare(count);
}

// A block can occur in many committed transactions, but only once in the
// running transaction. Keep that list separate so a hot inode does not turn
// successive fsyncs into repeated scans of the entire checkpoint backlog.
void Journal::dirty(Buffer& b) {
    changed_ = true;
    if (b.queued)
        return;
    b.queued = true;
    b.dirty_next = nullptr;
    if (dirty_tail_)
        dirty_tail_->dirty_next = &b;
    else
        dirty_head_ = &b;
    dirty_tail_ = &b;
    ++dirty_;
}

void Journal::put(uint64_t block, const uint8_t* data, bool is_data, unsigned valid) {
    auto* b = find(block);
    if (!b) {
        b = spare_;
        spare_ = b->next;
        --available_;
        auto& bin = buckets_[bucket(block, slots_)];
        b->block = block;
        b->next = nullptr;
        b->collision = bin;
        b->retired = nullptr;
        b->queued = false;
        bin = b;
        if (last_)
            last_->next = b;
        else
            first_ = b;
        last_ = b;
        if (!used_ && options_.schedule)
            options_.schedule(writer_.context, options_.commit_seconds);
        ++used_;
    }
    b->data = is_data;
    if (is_data) {
        contains_data_ = true;
        eligible_ = false; // Fast-commit records cannot carry file contents.
    }
    if (valid >= size_)
        __builtin_memcpy(b->bytes, data, size_);
    else {
        __builtin_memcpy(b->bytes, data, valid);
        __builtin_memset(b->bytes + valid, 0, size_ - valid);
    }
    dirty(*b);
}

bool Journal::replace_inode(uint64_t block, unsigned within, uint32_t ino, const uint8_t* data,
                            unsigned bytes) {
    auto* b = find(block);
    if (needs_fast_base() || !b || b->data || within >= size_ || bytes > size_ - within)
        return false;
    __builtin_memcpy(b->bytes + within, data, bytes);
    dirty(*b);
    track({ino, data, bytes});
    return true;
}

bool Journal::retire(uint64_t block, unsigned bit, unsigned count) {
    auto* b = find(block);
    if (!b || bit >= size_ * 8 || count > size_ * 8 - bit)
        return false;
    if (!b->retired) {
        b->retired = static_cast<uint8_t*>(allocate(size_, 16));
        if (!b->retired)
            return false;
        __builtin_memset(b->retired, 0, size_);
    }
    while (count && bit % 8) {
        b->retired[bit / 8] |= 1u << (bit % 8);
        ++bit;
        --count;
    }
    __builtin_memset(b->retired + bit / 8, 255, count / 8);
    if (count % 8)
        b->retired[(bit + count) / 8] |= (1u << (count % 8)) - 1;
    return true;
}

uint64_t Journal::offset(unsigned logical) const {
    const auto* run = map_->find(logical);
    return run ? uint64_t(run->owner + (logical - run->start)) * size_ : UINT64_MAX;
}

long Journal::write_log(unsigned logical, const uint8_t* data) {
    auto pos = offset(logical);
    if (pos == UINT64_MAX)
        return -TU_EIO;
    return writer_.write(writer_.context, pos, data, size_);
}

long Journal::fence() {
#if !__STDC_HOSTED__
    storage_profile::Scope profile(storage_profile::Phase::jbd2_fence, 0);
#endif
    return (options_.media_sync ? options_.media_sync : writer_.sync)(writer_.context);
}

// As in JBD2, a commit record becomes durable after a preflush and
// FUA write. The caller already fenced its dependencies. Only bypass the
// physical cache for a whole page exclusively owned by this journal.
long Journal::seal(unsigned logical, const uint8_t* data) {
    if (options_.seal && options_.aligned_log && size_ == memory::page_size) {
        const auto pos = offset(logical);
        if (pos == UINT64_MAX)
            return -TU_EIO;
        const auto error = options_.seal(writer_.context, pos, data, size_);
        if (error != -TU_ENOTSUP)
            return error;
    }
    if (auto e = write_log(logical, data))
        return e;
    return fence();
}

// Keep a zero stop marker in front of any stale log data. Grow the
// cleared prefix with demand (bounded per I/O by the natural descriptor
// batch), then restore only the consumed part at a checkpoint. No extra
// command per fsync, and no need to wipe an arbitrarily large FC area on
// mount. The caller must fence these writes before publishing the group.
long Journal::guard_fast(unsigned next) {
    if (next < fc_zero_end_)
        return 0;
    const auto batch = tags_per_block(size_) + 1;
    const auto requested = next - fc_first_ + 1;
    const auto step = requested < batch ? requested : batch;
    return clear_fast(next, step > fc_end_ - next ? fc_end_ + 1 : next + step);
}

long Journal::clear_fast(unsigned first, unsigned stop) {
    const auto batch = tags_per_block(size_) + 1;
    __builtin_memset(scratch_, 0, size_);
    for (auto slot = first; slot < stop;) {
        if (!batch_ || stop - slot == 1) {
            if (auto e = write_log(slot++, scratch_))
                return e;
            continue;
        }
        unsigned n = 0;
        while (n < batch && slot < stop) {
            const auto position = offset(slot++);
            if (position == UINT64_MAX)
                return -TU_EIO;
            batch_[n++] = {position, scratch_, size_};
        }
        if (auto e = options_.write_ranges(writer_.context, batch_, n))
            return e;
    }
    if (stop > fc_zero_end_)
        fc_zero_end_ = stop;
    return 0;
}

long Journal::start() {
    if (fast_) {
        // The previous owner may have left stale HEAD records after a clean
        // shutdown. Clear them while the journal still advertises s_start=0.
        if (auto e = guard_fast(fc_first_))
            return e;
        if (auto e = fence())
            return e;
    }
    return update_super(false);
}

long Journal::update_super(bool clean, bool suspend_fast) {
    put_be(super_ + 24, sequence_);
    put_be(super_ + 28, clean ? 0 : head_);
    put_be(super_ + 36, 0);
    put_be(super_ + 40, revoke | tag64 | v3 | (fast_ && !clean && !suspend_fast ? fast_area : 0));
    super_[80] = crc32c;
    put_be(super_ + 88, head_);
    put_be(super_ + super_sum, 0);
    put_be(super_ + super_sum, crc(~0u, super_, super_size));
    return seal(0, super_);
}

long Journal::open(partition::Writer writer, const Zones& map, unsigned size, unsigned blocks,
                   const uint8_t* uuid, bool has_fast, JournalOptions options) {
    if (map_ || super_ || size < 1024 || size > 4096 || (size & (size - 1)) || !map.find(0))
        return -TU_EINVAL;
    writer_ = writer;
    if (options.stage_metadata)
        writer_.write = options.stage_metadata;
    size_ = size;
    map_ = &map;
    options_ = options;
    super_ = static_cast<uint8_t*>(allocate(size, 16));
    scratch_ = static_cast<uint8_t*>(allocate(size, 16));
    if (!super_ || !scratch_)
        return -TU_ENOMEM;
    if (!writer.reader.read(writer.reader.context, offset(0), super_, size))
        return -TU_EIO;
    const auto* s = super_;
    const auto features = be(s + 40);
    if (be(s) != magic || be(s + 4) != super_v2 || be(s + 12) != size || be(s + 16) > blocks ||
        be(s + 16) < 1024 || !be(s + 20) || be(s + 20) >= be(s + 16) || be(s + 28) || be(s + 32) ||
        be(s + 64) != 1 || !same_record(s + 48, uuid, 16))
        return -TU_EIO;
    // Only a clean log may change checksum format. Reject contradictory
    // generations before modifying any on-disk state (journal_check_superblock).
    const auto compat = be(s + 36);
    if ((compat & ~v1) || (features & ~known_incompat) || be(s + 44))
        return -TU_ENOTSUP;
    if (features & (v2 | v3)) {
        if ((compat & v1) || (features & (v2 | v3)) == (v2 | v3))
            return -TU_EIO;
        if (s[80] != crc32c)
            return -TU_ENOTSUP;
        auto expected = be(s + super_sum);
        put_be(super_ + super_sum, 0);
        if (expected != crc(~0u, s, super_size))
            return -TU_EIO;
    }
    sequence_ = be(s + 24);
    seed_ = crc(~0u, s + 48, 16);
    start_ = be(s + 20);
    end_ = be(s + 16);
    const bool use_fast = has_fast && options.fast && options.data != DataMode::journal;
    // JBD2_DEFAULT_FAST_COMMIT_BLOCKS applies when s_num_fc_blks is zero.
    // Validate an advertised area even when mounting with nofast_commit.
    const auto n = be(s + 84) ? be(s + 84) : 256;
    if ((use_fast || (features & fast_area)) && (n > end_ - 1024 || n >= end_ - start_))
        return -TU_EIO;
    if (use_fast) {
        // JBD2 reserves one gap block before the fast-commit area.
        // A valid group needs a header slot and a trailing stop marker
        // after the gap. Readers such as Linux v6.12 and e2fsck 1.47 can
        // otherwise scan beyond s_maxlen when the last slot holds a TAIL.
        if (n >= 3) {
            fast_ = static_cast<uint8_t*>(allocate(size, 16));
            if (!fast_)
                return -TU_ENOMEM;
            fc_end_ = end_ - 1; // Dedicated stop block, never occupied by a TLV.
            end_ -= n;
            fc_first_ = fc_next_ = end_ + 1;
        } else if (options.require_fast) {
            return -TU_ENOTSUP;
        }
    }
    head_ = be(s + 88);
    if (head_ < start_ || head_ >= end_)
        head_ = start_;
    // As in jbd2_journal_get_max_txn_bufs, reserve space for descriptors
    // and commit/checkpoint progress. RAM is allocated only on first dirty.
    limit_ = (end_ - start_) / 3;
    const unsigned limits[] = {be(s + 72), be(s + 76), options.credits};
    for (auto max : limits)
        if (max && max < limit_)
            limit_ = max;
    if (limit_ < ext2::MutationWorkspace::capacity)
        return -TU_ENOTSUP;
    choose_start();
    // An internal journal owns these blocks for the entire mount. Never
    // bypass a physical cache page shared with unrelated metadata. A small
    // memory budget can always use the ordinary block-at-a-time path.
    if (options_.aligned_log && options_.write_ranges && size_ == memory::page_size)
        batch_ = static_cast<block::WriteSpan*>(
            allocate((1 + tags_per_block(size_)) * sizeof(*batch_), alignof(block::WriteSpan)));
    return 0;
}

unsigned Journal::maximum_log_blocks() const {
    const auto capacity = tags_per_block(size_);
    return limit_ + (limit_ + capacity - 1) / capacity + 1;
}

// Linux wraps the circular journal at j_last, before the fast-commit
// region. e2fsck 1.47.x instead wraps at j_fc_last, skipping the rest
// of a committed transaction after a crash. Make the boundary irrelevant
// to both readers. Only move the replay point on a clean journal or after
// a complete home checkpoint, never in the middle of a recovery chain.
void Journal::choose_start() {
    if (fast_ && end_ - head_ <= maximum_log_blocks())
        head_ = start_;
}

bool Journal::room_for_next() const {
    const auto need = maximum_log_blocks();
    return end_ - start_ - held_ > need && (!fast_ || end_ - head_ > need);
}

void Journal::record(bool fast, unsigned blocks) {
    if (fast)
        ++stats_.fast;
    else
        ++stats_.commits;
    stats_.logged_blocks += blocks;
#if !__STDC_HOSTED__
    tuning::ext4_commit(fast, uint64_t(blocks) * size_);
#endif
}

long Journal::log_full() {
#if !__STDC_HOSTED__
    storage_profile::Scope profile(storage_profile::Phase::jbd2_full, uint64_t(dirty_) * size_);
#endif
    const auto capacity = tags_per_block(size_);
    const bool folding = fc_next_ != fc_first_;
    const auto length = dirty_ + (dirty_ + capacity - 1) / capacity + 1;
    if (!dirty_ || length >= end_ - start_ - held_ || (fast_ && !folding && length >= end_ - head_))
        return -TU_EIO;
    // e2fsprogs 1.47 rejects an old FC HEAD following a full commit of
    // the same TID. Keep the FC replay point intact until its self-contained
    // replacement is durable. Force a non-wrapping transaction because
    // suspending FC also changes the journal's wrap boundary.
    const auto begin = folding ? (end_ - head_ > length ? head_ + 1 : start_) : head_;
    if (folding &&
        (held_ || dirty_ != used_ || begin == head_ || (begin < head_ && head_ - begin < length)))
        return -TU_EIO;
    auto pos = begin;
    auto advance = [&]() {
        auto current = pos++;
        if (pos == end_)
            pos = start_;
        return current;
    };
    const auto seq = __builtin_bswap32(sequence_);
    const auto payload_seed = crc(seed_, &seq, 4);
    for (auto* page = dirty_head_; page;) {
        auto* first = page;
        __builtin_memset(scratch_, 0, size_);
        header(scratch_, descriptor, sequence_);
        // Hash only escaped payloads and finish all tags before sealing this
        // descriptor. The dirty list and home-byte restoration stay in order.
        CrcStream streams[3];
        uint8_t* tags[3];
        unsigned at = 12, pending = 0;
        for (unsigned n = 0; page && n < capacity; ++n, page = page->dirty_next) {
            page->escaped = be(page->bytes) == magic;
            if (page->escaped)
                put_be(page->bytes, 0);
            put_be(scratch_ + at, page->block);
            put_be(scratch_ + at + 4, (page->escaped ? escape : 0) | (n ? same_uuid : 0) |
                                          (!page->dirty_next || n + 1 == capacity ? last_tag : 0));
            put_be(scratch_ + at + 8, page->block >> 32);
            streams[pending] = {page->bytes, payload_seed};
            tags[pending++] = scratch_ + at + 12;
            if (pending == 3) {
                crc_three(streams, size_);
                for (unsigned i = 0; i < pending; ++i)
                    put_be(tags[i], streams[i].state);
                pending = 0;
            }
            at += 16;
            if (!n) {
                __builtin_memcpy(scratch_ + at, super_ + 48, 16);
                at += 16;
            }
        }
        for (unsigned i = 0; i < pending; ++i)
            put_be(tags[i], crc(payload_seed, streams[i].data, size_));
        put_be(scratch_ + size_ - 4, crc(seed_, scratch_, size_));
        unsigned n = 0;
        auto submit = [&](const uint8_t* bytes) -> long {
            const auto logical = advance();
            const auto where = offset(logical);
            if (where == UINT64_MAX)
                return -TU_EIO;
            if (batch_)
                batch_[n++] = {where, bytes, size_};
            else if (auto e = writer_.write(writer_.context, where, bytes, size_))
                return e;
            return 0;
        };
        long error = submit(scratch_);
        for (auto* b = first; !error && b != page; b = b->dirty_next)
            error = submit(b->bytes);
        if (!error && batch_)
            error = options_.write_ranges(writer_.context, batch_, n);
        // Restore home bytes even on failure. No outstanding request can
        // borrow the snapshots once write_ranges returns.
        for (auto* b = first; b != page; b = b->dirty_next)
            if (b->escaped)
                put_be(b->bytes, magic);
        if (error)
            return error;
    }
    // The first barrier covers the descriptor stream and, for ordered mode,
    // every dirty data source which may become reachable from these images.
    if (auto e = options_.data == DataMode::ordered ? order_data() : fence())
        return e;
    __builtin_memset(scratch_, 0, size_);
    header(scratch_, commit_record, sequence_);
    if (options_.wall_seconds) {
        const auto now = options_.wall_seconds();
        put_be(scratch_ + 48, now >> 32);
        put_be(scratch_ + 52, now);
    }
    put_be(scratch_ + 16, crc(seed_, scratch_, size_));
    if (auto e = seal(advance(), scratch_))
        return e;
    if (folding) {
        head_ = begin;
        if (auto e = update_super(false, true))
            return e;
    }
    record(false, length);
    head_ = pos;
    ++sequence_;
    held_ += length;

    // Before returning clean file pages to the VM, make their new bytes
    // visible to a cold fill. The committed log remains their durability
    // guarantee until the checkpoint fence. Byte-only transports read the
    // shadow and can leave data at home until the checkpoint itself.
    if (contains_data_ && options_.write_ranges)
        if (auto e = write_data())
            return e;
    for (auto* b = dirty_head_; b; b = b->dirty_next)
        b->queued = false;
    dirty_ = 0;
    contains_data_ = false;
    recycle_fast();
    dirty_head_ = dirty_tail_ = nullptr;
    eligible_ = false; // FC begins only on a clean base after checkpoint().
    changed_ = false;
    return 0;
}

long Journal::write_data() {
    auto* spans = reinterpret_cast<block::WriteSpan*>(scratch_);
    unsigned count = 0;
    for (auto* b = dirty_head_; b; b = b->dirty_next) {
        if (!b->data)
            continue;
        spans[count++] = {b->block * size_, b->bytes, size_};
        if (count == size_ / sizeof(*spans)) {
            if (auto e = options_.write_ranges(writer_.context, spans, count))
                return e;
            count = 0;
        }
    }
    return count ? options_.write_ranges(writer_.context, spans, count) : 0;
}

long Journal::checkpoint() {
#if !__STDC_HOSTED__
    storage_profile::Scope profile(storage_profile::Phase::jbd2_checkpoint,
                                   uint64_t(used_) * size_);
#endif
    // No log or freed physical block is reused while any earlier image
    // could still be replayed. A single fence covers the latest metadata
    // and all file data submitted since the previous checkpoint.
    for (auto* b = first_; b; b = b->next) {
        if (b->data && options_.write_ranges)
            continue;
        if (auto e = writer_.write(writer_.context, b->block * size_, b->bytes, size_))
            return e;
    }
    if (fc_next_ != fc_first_) {
        if (auto e = clear_fast(fc_first_, fc_next_))
            return e;
    }
    if (auto e = fence())
        return e;
    choose_start();
    if (auto e = update_super(false))
        return e;
    ++stats_.checkpoints;
#if !__STDC_HOSTED__
    tuning::ext4_checkpoint();
#endif
    clear();
    return 0;
}

long Journal::sync() {
    if (failure_)
        return failure_;
    // Ordered commit already drains and fences all dirty data before its
    // commit block. A clean transaction can still have dirty mapped pages.
    // Journalled writeback itself calls commit(), so keep it outside log_full.
    // A fast sync orders its range even on a writeback mount. Other
    // writeback commits can publish metadata independently of data.
    const bool drains = changed_ && (options_.data == DataMode::ordered || can_fast());
    if (!drains || pending_data())
        if (auto error = writer_.sync(writer_.context))
            return error;
    return commit(true);
}

long Journal::commit(bool sync_only) {
    if (failure_)
        return failure_;
    if (!used_ || (sync_only && !changed_))
        return 0;
    long error = 0;
    if (sync_only && can_fast()) {
        error = log_fast();
    } else {
        if (dirty_)
            error = log_full();
        if (!error && (!sync_only || fc_next_ != fc_first_ || !room_for_next()))
            error = checkpoint();
    }
    // Even allocation errors from a transport can occur after submission.
    // Only a credit preparation failure, before publication, is retryable.
    if (error)
        failure_ = error;
    return error;
}

long Journal::close() {
    if (auto e = commit())
        return e;
    return update_super(true);
}
}
