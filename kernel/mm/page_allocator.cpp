// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/memory.hpp>
#if !__STDC_HOSTED__
#include <kernel/memory_lock.hpp>
#include <kernel/frame_cache.hpp>
#endif

namespace kernel::memory {
PageAllocator pages;

namespace {
bool overlaps(Range a, Range b) {
    return a.begin < b.end && b.begin < a.end;
}
}

// A run can span ownership shards. Acquire them by increasing index and
// release in reverse order so concurrent allocate/free paths cannot deadlock.
class PageAllocator::ShardGuard {
    PageAllocator& allocator_;
    uint32_t mask_;
#if !__STDC_HOSTED__
    x86::IrqState flags_;
#endif
public:
    ShardGuard(PageAllocator& allocator, uint32_t mask) : allocator_(allocator), mask_(mask) {
#if !__STDC_HOSTED__
        flags_ = x86::irq_save();
#endif
        for (auto bits = mask; bits; bits &= bits - 1)
            allocator_.shards_[__builtin_ctz(bits)].lock.lock();
    }

    ~ShardGuard() {
        for (auto bits = mask_; bits;) {
            const auto i = 31 - __builtin_clz(bits);
            bits &= ~(1u << i);
            allocator_.shards_[i].lock.unlock();
        }
#if !__STDC_HOSTED__
        x86::irq_restore(flags_);
#endif
    }
};

size_t PageAllocator::free_pages() const {
    size_t count = 0;
    for (const auto& shard : shards_)
        count += __atomic_load_n(&shard.free, __ATOMIC_RELAXED);
    return count;
}

size_t PageAllocator::free_spans() const {
    size_t count = 0;
    for (const auto& shard : shards_)
        count += __atomic_load_n(&shard.whole, __ATOMIC_RELAXED);
    return count;
}

namespace {
// Reduce adjacent pairs into one bit at their aligned base. At level N
// each surviving bit denotes an available run of 2^N frames.
constexpr uint64_t aligned_pairs(uint64_t bits, unsigned level) {
    const unsigned half = 1u << level;
    return (bits & (bits >> half)) & (UINT64_MAX / ((1ull << half) + 1));
}

unsigned word_rank(uint64_t bits) {
    if (bits == UINT64_MAX)
        return 7;
    unsigned level = 0;
    while (bits) {
        bits = aligned_pairs(bits, level);
        ++level;
    }
    return level;
}
}

// Caller owns the shard. Only relink when the largest available order
// changes. A completely available word can combine with its aligned peers.
void PageAllocator::refresh(size_t word) {
    const auto index = word / shard_words;
    auto& extent = extents_[index];
    auto& saved = extent.words[word % shard_words];
    const auto updated = extent.isolated ? 0 : word_rank(eligible_[word] & ~used_[word]);
    if (saved == updated)
        return;
    saved = updated;
    unsigned rank = 0;
    uint64_t complete = 0;
    for (size_t i = 0; i < shard_words; ++i) {
        if (extent.words[i] > rank)
            rank = extent.words[i];
        if (extent.words[i] == 7)
            complete |= 1ull << i;
    }
    if (complete)
        rank = 6 + word_rank(complete);
    if (rank == extent.rank)
        return;
    auto& shard = shards_[shard_for(word)];
    if (extent.rank) {
        if (extent.previous)
            extents_[extent.previous - 1].next = extent.next;
        else
            shard.heads[extent.rank] = extent.next;
        if (extent.next)
            extents_[extent.next - 1].previous = extent.previous;
        if (extent.rank == span_order + 1)
            __atomic_sub_fetch(&shard.whole, size_t(1), __ATOMIC_RELAXED);
    }
    extent.rank = rank;
    if (rank) {
        auto& head = shard.heads[rank];
        extent.previous = 0;
        extent.next = head;
        if (head)
            extents_[head - 1].previous = index + 1;
        head = index + 1;
        if (rank == span_order + 1)
            __atomic_add_fetch(&shard.whole, size_t(1), __ATOMIC_RELAXED);
    }
}

void PageAllocator::refresh_range(size_t first, size_t count) {
    for (auto word = first / 64; word <= (first + count - 1) / 64; ++word)
        refresh(word);
}

void PageAllocator::index_extents() {
    for (auto& shard : shards_) {
        shard.whole = 0;
        for (auto& head : shard.heads)
            head = 0;
    }
    for (size_t word = 0; word < words_; ++word) {
        if (word % shard_words == 0)
            extents_[word / shard_words] = {};
        refresh(word);
    }
}

// Compaction scans independently of the hot allocation bins. Quarantine only
// ordinary RAM, never an extent crossing reserved holes. No allocator lock
// survives the trip through reverse mappings, page tables or TLB shootdowns.
bool PageAllocator::isolate(Fragment& out, size_t visits, size_t max_moves) {
    const auto spans = words_ / shard_words;
    if (!spans || !visits || !max_moves || out.base)
        return false;
    if (visits > spans)
        visits = spans;
    for (size_t n = 0; n < visits; ++n) {
        const auto index = __atomic_fetch_add(&scan_, size_t(1), __ATOMIC_RELAXED) % spans;
        const auto first = index * shard_words;
        const auto id = shard_for(first);
        ShardGuard guard(*this, 1u << id);
        auto& extent = extents_[index];
        if (!extent.rank || extent.rank > span_order)
            continue;
        size_t busy = 0;
        for (size_t i = 0; i < shard_words; ++i) {
            if (eligible_[first + i] != UINT64_MAX) {
                busy = shard_words * 64;
                break;
            }
            out.occupied[i] = used_[first + i];
            busy += __builtin_popcountll(out.occupied[i]);
        }
        if (!busy || busy > max_moves || busy == shard_words * 64)
            continue;
        extent.isolated = true;
        out.base = first * 64 * page_size;
        refresh_range(first * 64, shard_words * 64);
        __atomic_sub_fetch(&shards_[id].free, shard_words * 64 - busy, __ATOMIC_RELAXED);
        return true;
    }
    return false;
}

bool PageAllocator::reopen(Fragment& source) {
    const auto first = source.base / (64 * page_size);
    if (!first || first % shard_words || first + shard_words > words_)
        return false;
    const auto id = shard_for(first);
    ShardGuard guard(*this, 1u << id);
    auto& extent = extents_[first / shard_words];
    if (!extent.isolated)
        return false;
    size_t available = 0;
    for (size_t i = 0; i < shard_words; ++i)
        available += __builtin_popcountll(~used_[first + i]);
    extent.isolated = false;
    refresh_range(first * 64, shard_words * 64);
    __atomic_add_fetch(&shards_[id].free, available, __ATOMIC_RELAXED);
    source.base = 0;
    return available == shard_words * 64;
}

// Use the smallest suitable bin, keeping whole extents for future large
// allocations. All searches are bounded by the page-table geometry.
uint64_t PageAllocator::take_order(size_t id, unsigned order) {
    auto& shard = shards_[id];
    unsigned rank = order + 1;
    while (rank <= span_order + 1 && !shard.heads[rank])
        ++rank;
    if (rank > span_order + 1)
        return 0;
    return claim_order(id, shard.heads[rank] - 1, order);
}

// The shard lock protects both the candidate's rank and its ownership bits.
uint64_t PageAllocator::claim_order(size_t id, size_t index, unsigned order) {
    auto& shard = shards_[id];
    const auto& extent = extents_[index];
    const size_t first = index * shard_words;
    const size_t count = size_t(1) << order;
    size_t page;
    if (order < 6) {
        size_t slot = 0;
        while (extent.words[slot] <= order)
            ++slot;
        auto word = first + slot;
        auto bits = eligible_[word] & ~used_[word];
        for (unsigned level = 0; level < order; ++level)
            bits = aligned_pairs(bits, level);
        const auto bit = __builtin_ctzll(bits);
        page = word * 64 + bit;
        used_[word] |= ((1ull << count) - 1) << bit;
        refresh(word);
    } else {
        uint64_t bits = 0;
        for (size_t i = 0; i < shard_words; ++i)
            if (extent.words[i] == 7)
                bits |= 1ull << i;
        for (unsigned level = 0; level < order - 6; ++level)
            bits = aligned_pairs(bits, level);
        const auto word = first + __builtin_ctzll(bits);
        page = word * 64;
        for (size_t i = 0; i < count / 64; ++i)
            used_[word + i] = UINT64_MAX;
        refresh_range(page, count);
    }
    __atomic_sub_fetch(&shard.free, count, __ATOMIC_RELAXED);
    return page * page_size;
}

bool PageAllocator::try_span_at(uint64_t address) {
    constexpr auto span = page_size << span_order;
    if (!address || address % span || address >= limit_ || span > limit_ - address)
        return false;
#if !__STDC_HOSTED__
    if (!allocation_context())
        return false;
#endif
    const size_t index = address / span;
    const auto id = shard_for(index * shard_words);
    ShardGuard guard(*this, 1u << id);
    // A whole span consists entirely of eligible, unowned frames. Isolated
    // spans leave the free index until the compactor reopens them.
    if (extents_[index].rank != span_order + 1)
        return false;
    claim_order(id, index, span_order);
    return true;
}

uint64_t PageAllocator::try_folio(unsigned order) {
    if (order > span_order)
        return 0;
#if !__STDC_HOSTED__
    if (!allocation_context())
        return 0;
    MemoryPin pin;
    const auto preferred = x86::current_cpu().id.value % shard_count;
#else
    const size_t preferred = 0;
#endif
    for (size_t n = 0; n < shard_count; ++n) {
        const auto id = (preferred + n) % shard_count;
        ShardGuard guard(*this, 1u << id);
        if (auto address = take_order(id, order))
            return address;
    }
    return 0;
}

uint32_t PageAllocator::release_mask(uint64_t address, size_t count) const {
    if (!count || address % page_size || address >= limit_ ||
        count > (limit_ - address) / page_size)
        return 0;
    const auto begin = address / page_size / (64 * shard_words);
    const auto end = (address / page_size + count - 1) / (64 * shard_words);
    if (end - begin >= shard_count - 1)
        return (1u << shard_count) - 1;
    uint32_t mask = 0;
    for (auto block = begin; block <= end; ++block)
        mask |= 1u << (block % shard_count);
    return mask;
}

// Single-page requests scan only this shard. eligible_ describes allocatable
// RAM; used_ records live ownership, including frames held in CPU caches.
uint64_t PageAllocator::take_single(size_t id, uint64_t minimum, uint64_t maximum) {
    auto& shard = shards_[id];
    if (!shard.free || minimum >= limit_)
        return 0;
    if (!minimum && maximum >= limit_)
        return take_order(id, 0);
    if (maximum > limit_)
        maximum = limit_;
    const auto first = (minimum + page_size - 1) / page_size, end = maximum / page_size;
    if (first >= end)
        return 0;
    // Eight adjacent bitmap words share a shard, avoiding cache-line bouncing.
    const auto blocks = (words_ + shard_words * shard_count - 1) / (shard_words * shard_count);
    const auto slots = blocks * shard_words;
    for (size_t n = 0; n < slots; ++n) {
        const auto slot = (shard.cursor + n) % slots;
        const auto word =
            (slot / shard_words * shard_count + id) * shard_words + slot % shard_words;
        if (word >= words_ || word * 64 >= end || word * 64 + 64 <= first ||
            extents_[word / shard_words].isolated)
            continue;
        auto available = eligible_[word] & ~used_[word];
        if (first > word * 64)
            available &= UINT64_MAX << (first - word * 64);
        if (end < word * 64 + 64)
            available &= UINT64_MAX >> (word * 64 + 64 - end);
        if (!available)
            continue;
        const auto bit = __builtin_ctzll(available);
        used_[word] |= 1ull << bit;
        refresh(word);
        __atomic_sub_fetch(&shard.free, size_t(1), __ATOMIC_RELAXED);
        shard.cursor = slot;
        return (word * 64 + bit) * page_size;
    }
    return 0;
}

// Build eligibility in two passes: usable regions add pages, then reserved
// regions remove them. Reserved firmware entries win even if maps overlap.
void PageAllocator::populate(const BootInfo& boot, Range kernel, Range info, Range bootstrap) {
    managed_ = 0;
    for (size_t i = 0; i < words_; ++i) {
        eligible_[i] = 0;
        used_[i] = 0;
    }
    for (auto& shard : shards_) {
        shard.free = 0;
        shard.cursor = 0;
    }
    for (size_t i = 0; i < boot.region_count(); ++i) {
        uint32_t type;
        auto range = boot.region(i, type);
        if (type != 1 || range.begin >= limit_)
            continue;
        if (range.end > limit_)
            range.end = limit_;
        for (auto page = (range.begin + page_size - 1) / page_size; page < range.end / page_size;
             ++page)
            eligible_[page / 64] |= 1ull << (page % 64);
    }
    for (size_t i = 0; i < boot.region_count(); ++i) {
        uint32_t type;
        auto range = boot.region(i, type);
        if (type == 1 || range.begin >= limit_ || range.begin == range.end)
            continue;
        if (range.end > limit_)
            range.end = limit_;
        for (auto page = range.begin / page_size; page < (range.end + page_size - 1) / page_size;
             ++page)
            eligible_[page / 64] &= ~(1ull << (page % 64));
    }
    for (size_t word = 0; word < words_; ++word) {
        auto bits = eligible_[word];
        while (bits) {
            const auto bit = __builtin_ctzll(bits);
            const uint64_t mask = 1ull << bit;
            bits &= ~mask;
            const uint64_t address = (word * 64 + bit) * page_size;
            const Range range{address, address + page_size};
            if (address < 0x100000 || overlaps(range, kernel) || overlaps(range, info) ||
                overlaps(range, bootstrap) || boot.overlaps_module(range) ||
                boot.overlaps_framebuffer(range))
                eligible_[word] &= ~mask;
            else {
                ++managed_;
                ++shards_[shard_for(word)].free;
            }
        }
    }
}

// Bootstrap metadata covers low RAM so page-table construction can start
// before the direct map makes all physical memory accessible.
bool PageAllocator::initialize(const BootInfo& boot, Range kernel, Range info, Range bootstrap) {
    eligible_ = bootstrap_;
    used_ = bootstrap_ + bootstrap_words;
    words_ = bootstrap_words;
    extents_ = initial_extents_;
    limit_ = physical_limit;
    populate(boot, kernel, info, bootstrap);
    index_extents();
    return free_pages() != 0;
}

size_t PageAllocator::metadata_bytes(uint64_t limit) {
    if (!limit || limit > direct_capacity)
        return 0;
    const auto words = (limit / page_size + 63) / 64;
    return words * 2 * sizeof(uint64_t) +
           ((words + shard_words - 1) / shard_words) * sizeof(Extent);
}

// Replace bootstrap bitmaps only during early initialization. Rebuilding
// eligibility must retain every low-memory allocation already made.
bool PageAllocator::expand(const BootInfo& boot, Range kernel, Range info, void* storage,
                           size_t bytes, uint64_t limit) {
    const auto required = metadata_bytes(limit);
    const auto start = reinterpret_cast<uintptr_t>(storage);
    if (!eligible_ || !storage || (start & 7) || !required || bytes < required || limit < limit_ ||
        (limit % page_size) || start > UINTPTR_MAX - required)
        return false;
    const Range target{start, start + required};
    const auto current = reinterpret_cast<uintptr_t>(extents_);
    if (overlaps(target,
                 {current, current + (words_ + shard_words - 1) / shard_words * sizeof(Extent)}) ||
        overlaps(target, {reinterpret_cast<uintptr_t>(eligible_),
                          reinterpret_cast<uintptr_t>(eligible_) + words_ * sizeof(uint64_t)}) ||
        overlaps(target, {reinterpret_cast<uintptr_t>(used_),
                          reinterpret_cast<uintptr_t>(used_) + words_ * sizeof(uint64_t)}))
        return false;
    auto* old_used = used_;
    const auto old_words = words_;
    words_ = (limit / page_size + 63) / 64;
    eligible_ = static_cast<uint64_t*>(storage);
    used_ = eligible_ + words_;
    extents_ = reinterpret_cast<Extent*>(used_ + words_);
    limit_ = limit;
    populate(boot, kernel, info);
    // Preserve table/metadata allocations made while only low RAM was usable.
    for (size_t i = 0; i < old_words; ++i) {
        used_[i] = old_used[i];
        auto bits = used_[i] & eligible_[i];
        while (bits) {
            bits &= bits - 1;
            __atomic_sub_fetch(&shards_[shard_for(i)].free, size_t(1), __ATOMIC_RELAXED);
        }
    }
    index_extents();
    return true;
}

// Prefer the current CPU's shard for the usual single-frame request. A
// second attempt drains cached frames before reporting physical exhaustion.
uint64_t PageAllocator::allocate(size_t count, size_t alignment, uint64_t minimum,
                                 uint64_t maximum) {
#if !__STDC_HOSTED__
    if (!allocation_context())
        return 0;
    MemoryPin pin;
    const auto preferred = x86::current_cpu().id.value % shard_count;
#else
    const size_t preferred = 0;
#endif
    if (!count || !alignment || (alignment & (alignment - 1)) || minimum >= limit_ ||
        maximum <= minimum)
        return 0;
    for (unsigned attempt = 0; attempt < 2; ++attempt) {
        if (count == 1 && alignment == 1) {
            for (size_t n = 0; n < shard_count; ++n) {
                const auto id = (preferred + n) % shard_count;
                ShardGuard guard(*this, 1u << id);
                if (const auto frame = take_single(id, minimum, maximum))
                    return frame;
            }
        } else {
            if (const auto frame = allocate_contiguous(count, alignment, minimum, maximum))
                return frame;
        }
#if !__STDC_HOSTED__
        if (!attempt && this == &pages)
            drain_frame_caches();
        else
            break;
#else
        break;
#endif
    }
    return 0;
}

// Contiguous extents may cross shards. The candidate must be checked and
// claimed under all relevant shard locks, rather than page by page.
uint64_t PageAllocator::allocate_contiguous(size_t count, size_t alignment, uint64_t minimum,
                                            uint64_t maximum) {
    if (!count || !alignment || (alignment & (alignment - 1)) || alignment > limit_ / page_size ||
        minimum >= limit_)
        return 0;
    if (maximum > limit_)
        maximum = limit_;
    const size_t first = (minimum + page_size - 1) / page_size;
    const size_t end = maximum / page_size;
    if (first >= end || count > end - first)
        return 0;
    for (size_t page = (first + alignment - 1) & ~(alignment - 1); page <= end - count;) {
        size_t offset = 0;
        {
            // Only the candidate run's shards participate. Ascending lock order
            // also covers ranges crossing stripe boundaries without a global lock.
            ShardGuard guard(*this, release_mask(page * page_size, count));
            for (; offset < count; ++offset) {
                const auto index = page + offset;
                const uint64_t mask = 1ull << (index % 64);
                if (!(eligible_[index / 64] & ~used_[index / 64] & mask) ||
                    extents_[index / (64 * shard_words)].isolated)
                    break;
            }
            if (offset == count) {
                for (size_t i = page; i < page + count; ++i) {
                    used_[i / 64] |= 1ull << (i % 64);
                    __atomic_sub_fetch(&shards_[shard_for(i / 64)].free, size_t(1),
                                       __ATOMIC_RELAXED);
                }
                refresh_range(page, count);
                return page * page_size;
            }
        }
        page = (page + offset + alignment) & ~(alignment - 1);
#if !__STDC_HOSTED__
        if ((page & 511) == 0)
            memory_checkpoint();
#endif
    }
    return 0;
}

bool PageAllocator::release(uint64_t address, size_t count) {
#if !__STDC_HOSTED__
    if (!allocation_context())
        return false;
#endif
    const auto mask = release_mask(address, count);
    if (!mask)
        return false;
    ShardGuard guard(*this, mask);
    return release_unlocked(address, count);
}

// Claim several frames under each visited shard lock to amortize locking.
// The returned frames need not form a contiguous physical extent.
size_t PageAllocator::allocate_batch(uint64_t* frames, size_t capacity) {
    if (!frames || capacity > batch_capacity)
        return 0;
#if !__STDC_HOSTED__
    if (!allocation_context())
        return 0;
    MemoryPin pin;
    const auto preferred = x86::current_cpu().id.value % shard_count;
#else
    const size_t preferred = 0;
#endif
    size_t count = 0;
    for (size_t n = 0; n < shard_count && count < capacity; ++n) {
        const auto id = (preferred + n) % shard_count;
        ShardGuard guard(*this, 1u << id);
        while (count < capacity) {
            const auto frame = take_single(id, 0, UINT64_MAX);
            if (!frame)
                break;
            frames[count++] = frame;
        }
    }
    return count;
}

// Batch release is all-or-nothing: reject malformed or duplicate frames
// before returning any ownership bits to the allocator.
bool PageAllocator::release_batch(const uint64_t* frames, size_t count) {
    if (!frames || count > batch_capacity)
        return false;
#if !__STDC_HOSTED__
    if (!allocation_context())
        return false;
#endif
    uint32_t mask = 0;
    for (size_t i = 0; i < count; ++i) {
        const auto part = release_mask(frames[i], 1);
        if (!part)
            return false;
        mask |= part;
    }
    ShardGuard guard(*this, mask);
    // Validate the entire batch, including duplicates, before changing ownership.
    for (size_t i = 0; i < count; ++i) {
        const auto address = frames[i];
        if (address % page_size || address >= limit_)
            return false;
        const auto page = address / page_size;
        if (!(eligible_[page / 64] & used_[page / 64] & (1ull << (page % 64))))
            return false;
        for (size_t j = 0; j < i; ++j)
            if (frames[j] == address)
                return false;
    }
    for (size_t i = 0; i < count; ++i)
        release_unlocked(frames[i], 1);
    return true;
}

bool PageAllocator::release_unlocked(uint64_t address, size_t count) {
    if (!count || address % page_size || address >= limit_ ||
        count > (limit_ - address) / page_size)
        return false;
    const size_t first = address / page_size;
    // Validate the entire run before changing any bits.
    for (size_t page = first; page < first + count; ++page)
        if (!(eligible_[page / 64] & used_[page / 64] & (1ull << (page % 64))))
            return false;
    for (size_t page = first; page < first + count; ++page) {
        used_[page / 64] &= ~(1ull << (page % 64));
        auto& shard = shards_[shard_for(page / 64)];
        if (!extents_[page / (64 * shard_words)].isolated)
            __atomic_add_fetch(&shard.free, size_t(1), __ATOMIC_RELAXED);
        const auto word = page / 64;
        shard.cursor = word / (shard_words * shard_count) * shard_words + word % shard_words;
    }
    refresh_range(first, count);
    return true;
}
}
