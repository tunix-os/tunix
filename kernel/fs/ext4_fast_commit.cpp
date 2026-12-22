// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// On-disk contract: Linux v6.12 fs/ext4/{fast_commit.c,fast_commit.h}.
// Each sync contributes complete TLVs through a checksummed TAIL. The next
// sync starts a new block, but uses the same journal transaction sequence.
#include <kernel/ext4_journal.hpp>
#include <kernel/ext2_htree.hpp>
#if !__STDC_HOSTED__
#include <kernel/storage_profile.hpp>
#endif

namespace kernel::ext4 {
namespace {
constexpr unsigned tlv = 4, head_bytes = tlv + 8, tail_bytes = tlv + 8;
constexpr unsigned range_bytes = tlv + 16, inode_prefix = tlv + 4;
constexpr uint16_t add_range = 1, inode_tag = 6, pad_tag = 7, tail_tag = 8, head_tag = 9;
}

// Both buffers and their pages are already owned. Splitting a record
// across two journal blocks would make the replay scanner distrust it.
bool Journal::pad_fast() {
    if (!spare_ || !fc_used_ || fc_used_ > size_ - tlv || fc_pages_ + 1 >= fc_end_ - fc_next_ ||
        used_ + fc_pages_ >= limit_)
        return false;

    auto* frame = spare_;
    spare_ = frame->next;
    --available_;
    frame->next = nullptr;
    if (fc_tail_)
        fc_tail_->next = frame;
    else
        fc_head_ = frame;
    fc_tail_ = frame;
    ++fc_pages_;

    auto* p = frame->bytes;
    __builtin_memcpy(p, fast_, fc_used_);
    ext2::htree::p16(p + fc_used_, pad_tag);
    ext2::htree::p16(p + fc_used_ + 2, size_ - fc_used_ - tlv);
    __builtin_memset(p + fc_used_ + tlv, 0, size_ - fc_used_ - tlv);
    fc_crc_ = crc(fc_crc_, p, size_);
    fc_used_ = fc_inode_ = fc_offset_ = fc_range_ = 0;
    return true;
}

void Journal::recycle_fast() {
    if (fc_tail_) {
        fc_tail_->next = spare_;
        spare_ = fc_head_;
        available_ += fc_pages_;
    }
    fc_head_ = fc_tail_ = nullptr;
    fc_pages_ = fc_crc_ = fc_used_ = fc_inode_ = fc_offset_ = fc_range_ = 0;
}

void Journal::FileEdit::extend(uint64_t file_block, uint64_t disk_block) {
    if (!raw)
        return;
    if (file_block >= UINT32_MAX ||
        (count && (uint64_t(logical) + count != file_block || physical + count != disk_block))) {
        raw = nullptr;
        return;
    }
    if (!count) {
        logical = file_block;
        physical = disk_block;
    }
    ++count;
}

unsigned Journal::FileEdit::replay_bytes() const {
    using namespace ext2::htree;
    if (!ino || !raw || bytes < 128 || bytes == 129 || count > initialized_limit)
        return 0;
    const unsigned len = 128 + (bytes > 128 ? u16(raw + 128) : 0);
    // Both Linux ext4_ext_replay_set_iblocks and e2fsck rebuild i_blocks
    // from the extent tree. That misses a separate ACL/xattr block. Use
    // physical logging for such files and for old extended inodes lacking
    // the extra_isize/checksum header required by e2fsck's FC decoder.
    // e2fsck 1.47 rebuilds the extent tree at each inode transition
    // and TAIL. Unlike Linux's ext4_fc_replay_check_excluded(), it can
    // allocate a tree block over data described by a *later* ADD_RANGE.
    // Only emit ranges replayable entirely inside i_block. Physical JBD2
    // records preserve the original allocation for external trees.
    const bool external_tree = count && u16(raw + 40 + 6); // i_block[0].eh_depth
    if (external_tree || len > bytes || (bytes > 128 && len < 132) || u32(raw + 104) ||
        u16(raw + 118))
        return 0;
    return len;
}

void Journal::track(FileEdit edit) {
    using namespace ext2::htree;
    if (!eligible_)
        return;
    const auto len = edit.replay_bytes();
    if (!len || fc_next_ >= fc_end_) {
        eligible_ = false;
        return;
    }
    const auto ino = edit.ino;
    const auto* raw = edit.raw;
    const auto logical = edit.logical;
    const auto physical = edit.physical;
    auto count = edit.count;
    // Keep the newest inode state at the end of this unsealed record.
    // Adjacent writes can share one ADD_RANGE if both address spaces are
    // contiguous, up to the largest initialized ext4 extent. Never combine
    // across a durable tail, another inode, a hole or an allocation gap.
    if (fc_used_ && fc_inode_ == ino && fc_offset_ + len == fc_used_) {
        if (count && fc_range_) {
            auto* range = fast_ + fc_range_;
            const auto previous = u16(range + 8);
            const auto block = uint64_t(u16(range + 10)) << 32 | u32(range + 12);
            if (uint64_t(u32(range + 4)) + previous == logical && block + previous == physical &&
                count <= initialized_limit - previous) {
                p16(range + 8, previous + count);
                count = 0;
            }
        }
        if (!count) {
            __builtin_memcpy(fast_ + fc_offset_, raw, len);
            return;
        }
        // Replace only the trailing INODE header, number and body. All
        // previous ranges remain in order before the new range and inode.
        fc_used_ = fc_offset_ - inode_prefix;
    }
    const bool head = !fc_used_ && !fc_pages_ && fc_next_ == fc_first_;
    const auto needed =
        (head ? head_bytes : 0) + (count ? range_bytes : 0) + inode_prefix + len + tail_bytes;
    if (needed > size_ || (needed > size_ - fc_used_ && !pad_fast())) {
        eligible_ = false;
        return;
    }
    auto tag = [&](uint16_t type, uint16_t length) {
        auto* p = fast_ + fc_used_;
        p16(p, type);
        p16(p + 2, length);
        fc_used_ += 4 + length;
        return p + 4;
    };
    if (head) {
        auto* p = tag(head_tag, 8);
        p32(p, 0);
        p32(p + 4, sequence_);
    }
    fc_range_ = 0;
    if (count) {
        fc_range_ = fc_used_ + 4;
        auto* p = tag(add_range, 16);
        p32(p, ino);
        p32(p + 4, logical);
        p16(p + 8, count);
        p16(p + 10, physical >> 32);
        p32(p + 12, physical);
    }
    auto* p = tag(inode_tag, 4 + len);
    p32(p, ino);
    __builtin_memcpy(p + 4, raw, len);
    fc_inode_ = ino;
    fc_offset_ = fc_used_ - len;
}

long Journal::log_fast() {
#if !__STDC_HOSTED__
    storage_profile::Scope profile(storage_profile::Phase::jbd2_fast,
                                   uint64_t(fc_pages_ + 1) * size_);
#endif
    using namespace ext2::htree;
    auto* tail = fast_ + fc_used_;
    __builtin_memset(tail, 0, size_ - fc_used_);
    p16(tail, tail_tag);
    p16(tail + 2, size_ - fc_used_ - tlv);
    p32(tail + tlv, sequence_);
    p32(tail + tlv + 4, crc(fc_crc_, fast_, fc_used_ + tlv + 4));

    // A previous mount may have used these blocks for arbitrary file
    // data (data=journal, nofast_commit). End the scan explicitly so
    // readers cannot follow old tags after our last checksum. Each group
    // keeps its first block zero until data, continuation and stop marker
    // are stable, then publishes that first block with a single FUA.
    const auto next = fc_next_ + fc_pages_ + 1;
    if (auto e = guard_fast(next))
        return e;
    if (fc_head_) {
        unsigned at = fc_next_ + 1;
        for (auto* b = fc_head_->next; b; b = b->next)
            if (auto e = write_log(at++, b->bytes))
                return e;
        if (auto e = write_log(at, fast_))
            return e;
    }
    if (auto e = order_data())
        return e;
    if (auto e = seal(fc_next_, fc_head_ ? fc_head_->bytes : fast_))
        return e;

    record(true, fc_pages_ + 1);
    fc_next_ = next;
    recycle_fast();
    changed_ = false;
    return 0;
}
}
