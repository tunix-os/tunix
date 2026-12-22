// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/fat32_mutation.hpp>
#include <tunix/abi.h>

namespace kernel::fat32 {
namespace {
uint16_t u16(const uint8_t* p) {
    return uint16_t(p[0]) | uint16_t(p[1]) << 8;
}

uint32_t u32(const uint8_t* p) {
    return u16(p) | uint32_t(u16(p + 2)) << 16;
}

void p16(uint8_t* p, uint16_t v) {
    p[0] = v;
    p[1] = v >> 8;
}

void p32(uint8_t* p, uint32_t v) {
    p16(p, v);
    p16(p + 2, v >> 16);
}

void stamp(uint8_t* raw, uint64_t seconds, bool created = false) {
    // Interchange timestamps are UTC, with FAT's two-second modification precision.
    uint64_t days = seconds / 86400;
    unsigned year = 1970, month = 1;
    auto leap = [](unsigned y) { return !(y % 4) && (y % 100 || !(y % 400)); };
    while (year < 2108 && days >= 365 + unsigned(leap(year)))
        days -= 365 + unsigned(leap(year++));
    constexpr unsigned months[]{31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    while (month < 12 && days >= months[month - 1] + unsigned(month == 2 && leap(year))) {
        days -= months[month - 1] + unsigned(month == 2 && leap(year));
        ++month;
    }
    if (year < 1980) {
        year = 1980;
        month = 1;
        days = 0;
        seconds = 0;
    }
    if (year > 2107) {
        year = 2107;
        month = 12;
        days = 30;
        seconds = 86398;
    }
    const auto date = uint16_t((year - 1980) << 9 | month << 5 | unsigned(days + 1));
    const auto time =
        uint16_t((seconds % 86400 / 3600) << 11 | (seconds % 3600 / 60) << 5 | (seconds % 60 / 2));
    p16(raw + 22, time);
    p16(raw + 24, date);
    if (created) {
        raw[13] = uint8_t((seconds % 2) * 100);
        p16(raw + 14, time);
        p16(raw + 16, date);
        p16(raw + 18, date);
    }
}

long name_units(const char* name, uint16_t* out, unsigned& count) {
    if (!name || !*name)
        return -TU_EINVAL;
    unsigned bytes = 0;
    count = 0;
    while (name[bytes]) {
        if (bytes == name_limit)
            return -TU_ENAMETOOLONG;
        uint32_t c = uint8_t(name[bytes++]);
        unsigned extra = 0;
        uint32_t minimum = 0;
        if (c >= 0x80) {
            if (c >= 0xc2 && c <= 0xdf) {
                c &= 31;
                extra = 1;
                minimum = 0x80;
            } else if (c >= 0xe0 && c <= 0xef) {
                c &= 15;
                extra = 2;
                minimum = 0x800;
            } else if (c >= 0xf0 && c <= 0xf4) {
                c &= 7;
                extra = 3;
                minimum = 0x10000;
            } else
                return -TU_EINVAL;
            while (extra--) {
                if (bytes == name_limit)
                    return -TU_ENAMETOOLONG;
                const unsigned next = uint8_t(name[bytes]);
                if ((next & 0xc0) != 0x80)
                    return -TU_EINVAL;
                c = c << 6 | (next & 63);
                ++bytes;
            }
            if (c < minimum)
                return -TU_EINVAL;
        }
        if (c < 32 || c == 127 || c > 0x10ffff || (c >= 0xd800 && c <= 0xdfff) || c == '/' ||
            c == '\\' || c == ':' || c == '*' || c == '?' || c == '"' || c == '<' || c == '>' ||
            c == '|')
            return -TU_EINVAL;
        if (c >= 0x10000) {
            if (count > 253)
                return -TU_ENAMETOOLONG;
            c -= 0x10000;
            out[count++] = 0xd800 + (c >> 10);
            out[count++] = 0xdc00 + (c & 1023);
        } else {
            if (count == 255)
                return -TU_ENAMETOOLONG;
            out[count++] = uint16_t(c);
        }
    }
    if (out[count - 1] == '.' || out[count - 1] == ' ')
        return -TU_EINVAL;
    return 0;
}
}

class Mutator::Edit {
    Mutator& m_;
    uint32_t free_, hint_;

public:
    bool published = false;

    explicit Edit(Mutator& m) : m_(m), free_(m.free_), hint_(m.hint_) {
        m.active_ = true;
        m.work_->used = 0;
        m.work_->fresh_count = 0;
        m.work_->retired_count = 0;
    }

    ~Edit() {
        if (!published) {
            m_.free_ = free_;
            m_.hint_ = hint_;
            m_.cursor_ = {};
            m_.chain_.valid = false;
        }
        m_.active_ = false;
        m_.work_->used = 0;
        m_.work_->fresh_count = 0;
        m_.work_->retired_count = 0;
    }
};

long Mutator::fail(long error) {
    if (!failure_) {
        failure_ = error < 0 ? error : -TU_EIO;
        writer_.poison(writer_.context, failure_);
    }
    return failure_;
}

long Mutator::read(uint64_t offset, void* output, size_t bytes) const {
    if (failure_)
        return failure_;
    if (offset > volume_.bytes_ || bytes > volume_.bytes_ - offset)
        return -TU_EIO;
    if (!active_)
        return writer_.reader.read(writer_.reader.context, offset, output, bytes) ? 0 : -TU_EIO;
    auto* out = static_cast<uint8_t*>(output);
    while (bytes) {
        const size_t within = offset % 4096, amount = bytes < 4096 - within ? bytes : 4096 - within;
        const uint8_t* staged = nullptr;
        if (active_)
            for (unsigned i = 0; i < work_->used; ++i)
                if (work_->pages[i].number == offset / 4096)
                    staged = work_->pages[i].data;
        if (staged)
            for (size_t i = 0; i < amount; ++i)
                out[i] = staged[within + i];
        else if (!writer_.reader.read(writer_.reader.context, offset, out, amount))
            return -TU_EIO;
        out += amount;
        offset += amount;
        bytes -= amount;
    }
    return 0;
}

long Mutator::patch(uint64_t offset, const void* input, size_t bytes) {
    if (!active_ || offset > volume_.bytes_ || bytes > volume_.bytes_ - offset)
        return -TU_EIO;
    const auto* in = static_cast<const uint8_t*>(input);
    while (bytes) {
        MutationWorkspace::Page* page = nullptr;
        for (unsigned i = 0; i < work_->used; ++i)
            if (work_->pages[i].number == offset / 4096)
                page = &work_->pages[i];
        if (!page) {
            if (work_->used == 64)
                return -TU_E2BIG;
            page = &work_->pages[work_->used++];
            page->number = uint32_t(offset / 4096);
            const auto begin = uint64_t(page->number) * 4096;
            const size_t amount =
                volume_.bytes_ - begin < 4096 ? size_t(volume_.bytes_ - begin) : 4096;
            if (!writer_.reader.read(writer_.reader.context, begin, page->data, amount))
                return -TU_EIO;
        }
        page->dirty = true;
        const size_t within = offset % 4096, amount = bytes < 4096 - within ? bytes : 4096 - within;
        for (size_t i = 0; i < amount; ++i)
            page->data[within + i] = in[i];
        in += amount;
        offset += amount;
        bytes -= amount;
    }
    return 0;
}

long Mutator::info() {
    uint8_t values[8];
    p32(values, free_);
    p32(values + 4, hint_);
    if (info_)
        if (auto e = patch(uint64_t(info_) * writer_.reader.sector_bytes + 488, values, 8))
            return e;
    if (backup_info_)
        if (auto e = patch(uint64_t(backup_info_) * writer_.reader.sector_bytes + 488, values, 8))
            return e;
    return 0;
}

long Mutator::commit(bool durable, bool publish_boundary) {
    if (durable && pending_data_) {
        if (auto error = writer_.sync(writer_.context))
            return fail(error);
        pending_data_ = false;
    }
    if (durable)
        if (auto e = info())
            return e;
    const bool fresh = work_->fresh_count != 0;
    for (unsigned pass = fresh ? 0 : 1; pass < 2; ++pass) {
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

        if (pass == 0) {
            // Publish exact new-cluster byte ranges, not whole staging pages: a
            // sub-page cluster may share a physical page with the end of a FAT.
            for (unsigned i = 0; i < work_->fresh_count; ++i) {
                auto offset = work_->fresh[i].offset;
                size_t left = work_->fresh[i].bytes;
                while (left) {
                    const auto within = offset % 4096;
                    const auto amount = left < 4096 - within ? left : 4096 - within;
                    const uint8_t* data = nullptr;
                    for (unsigned j = 0; j < work_->used; ++j)
                        if (work_->pages[j].number == offset / 4096)
                            data = work_->pages[j].data + within;
                    if (!data)
                        return fail(-TU_EIO);
                    if (auto e = writer_.write(writer_.context, offset, data, amount))
                        return fail(e);
                    offset += amount;
                    left -= amount;
                }
            }
        } else {
            // Fresh data has reached media. Install its canonical owner before
            // publishing the FAT links and directory entry that expose it.
            if (publish_boundary)
                if (auto error = writer_.publish_pages(writer_.context))
                    return fail(error);
            for (unsigned i = 0; i < work_->used; ++i) {
                const auto& page = work_->pages[i];
                const auto offset = uint64_t(page.number) * 4096;
                const size_t bytes =
                    volume_.bytes_ - offset < 4096 ? size_t(volume_.bytes_ - offset) : 4096;
                if (auto e = writer_.write(writer_.context, offset, page.data, bytes))
                    return fail(e);
            }
        }
        publication.finish();
        if (pass == 1 && !fresh && !durable && writer_.defer_data) {
            pending_data_ = true;
            return 0;
        }
        if (auto e = writer_.sync(writer_.context))
            return fail(e);
    }
    return 0;
}

long Mutator::commit_resize(const Entry& old, const Entry& next, bool resident_boundary) {
    const auto earlier = old.size < next.size ? old.size : next.size;
    if (!resident_boundary || old.size == next.size || !(earlier % 4096))
        return commit();

    auto& page = work_->boundary;
    page.page = earlier / 4096;
    const auto remaining = next.size - page.page * 4096;
    page.valid = remaining < 4096 ? unsigned(remaining) : 4096;
    // Volume's reader uses this edit's staged FAT, including freshly added
    // clusters and the shortened chain. Read the staged data through it too.
    if (auto error = volume_.layout(next, page.page, page.layout))
        return error;
    __builtin_memset(page.data, 0, sizeof(page.data));
    for (unsigned i = 0; i < page.layout.count; ++i) {
        const auto& extent = page.layout.extents[i];
        const auto valid = page.valid - extent.offset;
        if (auto error = read(extent.disk, page.data + extent.offset,
                              extent.bytes < valid ? extent.bytes : valid))
            return error;
    }

    const auto error = writer_.prepare_pages(writer_.context, &page, 1);
    const auto result = error ? error : commit(true, true);
    writer_.finish_pages(writer_.context);
    return result;
}

long Mutator::fat(uint32_t cluster, uint32_t& value) const {
    if (cluster >= volume_.clusters_ + 2)
        return -TU_EIO;
    uint8_t raw[4];
    if (auto e = read(volume_.fat_ + uint64_t(volume_.active_) * volume_.fat_bytes_ +
                          uint64_t(cluster) * 4,
                      raw, 4))
        return e;
    value = u32(raw) & 0x0fffffff;
    if (volume_.mirrored_)
        for (unsigned i = 1; i < volume_.fats_; ++i) {
            if (auto e =
                    read(volume_.fat_ + uint64_t(i) * volume_.fat_bytes_ + uint64_t(cluster) * 4,
                         raw, 4))
                return e;
            if ((u32(raw) & 0x0fffffff) != value)
                return -TU_EIO;
        }
    return 0;
}

long Mutator::set_fat(uint32_t cluster, uint32_t value) {
    cursor_ = {};
    chain_.valid = false;
    uint32_t previous;
    if (auto e = fat(cluster, previous))
        return e;
    for (unsigned i = 0; i < volume_.fats_; ++i) {
        if (!volume_.mirrored_ && i != volume_.active_)
            continue;
        const auto offset = volume_.fat_ + uint64_t(i) * volume_.fat_bytes_ + uint64_t(cluster) * 4;
        uint8_t raw[4];
        if (auto e = read(offset, raw, 4))
            return e;
        p32(raw, (u32(raw) & 0xf0000000) | (value & 0x0fffffff));
        if (auto e = patch(offset, raw, 4))
            return e;
    }
    return 0;
}

long Mutator::allocate(uint32_t& output) {
    if (!free_)
        return -TU_ENOSPC;
    if (work_->fresh_count == 16)
        return -TU_E2BIG;
    for (uint32_t i = 0; i < volume_.clusters_; ++i) {
        const uint32_t cluster = 2 + (hint_ - 2 + i) % volume_.clusters_;
        bool retiring = false;
        for (unsigned j = 0; j < work_->retired_count; ++j)
            retiring |= work_->retired[j] == cluster;
        if (retiring)
            continue;
        uint32_t value;
        if (auto e = fat(cluster, value))
            return e;
        if (value)
            continue;
        if (auto e = set_fat(cluster, 0x0fffffff))
            return e;
        const uint8_t zero[512]{};
        for (unsigned offset = 0; offset < volume_.cluster_bytes_; offset += 512)
            if (auto e = patch(volume_.address(cluster) + offset, zero, sizeof(zero)))
                return e;
        work_->fresh[work_->fresh_count++] = {volume_.address(cluster), volume_.cluster_bytes_};
        --free_;
        hint_ = cluster + 1 < volume_.clusters_ + 2 ? cluster + 1 : 2;
        output = cluster;
        return 0;
    }
    return -TU_ENOSPC;
}

long Mutator::free_cluster(uint32_t cluster) {
    if (work_->retired_count == 64)
        return -TU_E2BIG;
    if (cluster < 2 || cluster >= volume_.clusters_ + 2 || free_ == volume_.clusters_)
        return -TU_EIO;
    uint32_t value;
    if (auto e = fat(cluster, value))
        return e;
    if (!value || value == 0x0ffffff7)
        return -TU_EIO;
    if (auto e = set_fat(cluster, 0))
        return e;
    work_->retired[work_->retired_count++] = cluster;
    ++free_;
    if (cluster < hint_)
        hint_ = cluster;
    return 0;
}

long Mutator::cluster_at(uint32_t first, uint32_t index, uint32_t& output) const {
    if (index >= volume_.clusters_)
        return -TU_EIO;
    const bool resume = cursor_.first == first && cursor_.cluster >= 2 && cursor_.index <= index;
    uint32_t current = resume ? cursor_.cluster : first;
    for (uint32_t i = resume ? cursor_.index : 0;; ++i) {
        if (current < 2 || current >= volume_.clusters_ + 2)
            return -TU_EIO;
        if (i == index) {
            cursor_ = {first, i, current};
            output = current;
            return 0;
        }
        if (auto e = volume_.link(current, current))
            return e;
    }
}

long Mutator::slot(const Entry& directory, uint32_t index, uint64_t& offset) const {
    if (index >= directory_slots)
        return -TU_ENOSPC;
    uint32_t cluster;
    if (auto e = cluster_at(directory.cluster,
                            uint32_t(uint64_t(index) * 32 / volume_.cluster_bytes_), cluster))
        return e;
    offset = volume_.address(cluster) + (uint64_t(index) * 32) % volume_.cluster_bytes_;
    return 0;
}

long Mutator::open(partition::Writer writer, MutationWorkspace& work) {
    if (bool(writer.begin_edit) != bool(writer.end_edit))
        return -TU_EINVAL;
    if (bool(writer.prepare_pages) != bool(writer.publish_pages) ||
        bool(writer.prepare_pages) != bool(writer.finish_pages) ||
        (writer.prepare_pages && !writer.begin_edit))
        return -TU_EINVAL;
    if (work_ || !writer.write || !writer.sync || !writer.poison)
        return -TU_EINVAL;
    if (auto e = volume_.open(writer.reader))
        return e;
    writer_ = writer;
    work_ = &work;
    volume_.reader_ = {this, writer.reader.sectors, writer.reader.sector_bytes,
                       [](void* p, uint64_t off, void* out, size_t n) {
                           return !static_cast<Mutator*>(p)->read(off, out, n);
                       }};
    uint8_t boot[512];
    if (auto e = read(0, boot, 512))
        return e;
    const auto info = u16(boot + 48), backup = u16(boot + 50), reserved = u16(boot + 14);
    auto check_info = [&](unsigned sector) -> long {
        uint8_t bytes[512];
        if (auto e = read(uint64_t(sector) * writer.reader.sector_bytes, bytes, sizeof(bytes)))
            return e;
        return u32(bytes) == 0x41615252 && u32(bytes + 484) == 0x61417272 &&
                       u32(bytes + 508) == 0xaa550000
                   ? 0
                   : -TU_EIO;
    };
    if (info != 0xffff) {
        if (auto e = check_info(info))
            return e;
        info_ = info;
    }
    if (info_ && backup && backup != 0xffff && unsigned(backup) + info_ < reserved) {
        if (auto e = check_info(backup + info_))
            return e;
        backup_info_ = backup + info_;
    }
    for (uint32_t cluster = 2; cluster < volume_.clusters_ + 2; ++cluster) {
        uint32_t value;
        if (auto e = fat(cluster, value))
            return e;
        if (!value)
            ++free_;
    }
    Edit edit(*this);
    uint32_t flags;
    if (auto e = fat(1, flags))
        return e;
    if (auto e = set_fat(1, flags & ~(1u << 27)))
        return e;
    if (auto e = commit())
        return e;
    edit.published = true;
    mounted_ = true;
    return 0;
}

long Mutator::sync() {
    if (failure_)
        return failure_;
    if (!mounted_)
        return -TU_EINVAL;
    const auto e = writer_.sync(writer_.context);
    if (!e)
        pending_data_ = false;
    return e && e != -TU_EAGAIN ? fail(e) : e;
}

long Mutator::close() {
    if (failure_)
        return failure_;
    if (!mounted_)
        return 0;
    if (auto e = sync())
        return e;
    Edit edit(*this);
    uint32_t flags;
    if (auto e = fat(1, flags))
        return e;
    if (auto e = set_fat(1, flags | (1u << 27)))
        return e;
    if (auto e = commit())
        return e;
    edit.published = true;
    mounted_ = false;
    return 0;
}

long Mutator::store(const Entry& entry, uint64_t now) {
    if (!entry.linked || entry.identity == 1)
        return 0;
    if (entry.identity < 2)
        return -TU_EIO;
    uint8_t raw[32];
    if (auto e = read(entry.identity - 2, raw, sizeof(raw)))
        return e;
    if (!raw[0] || raw[0] == 0xe5 || raw[11] == 0x0f)
        return -TU_EIO;
    p16(raw + 20, entry.cluster >> 16);
    p16(raw + 26, entry.cluster);
    p32(raw + 28, entry.size);
    raw[11] = entry.attributes;
    stamp(raw, now);
    return patch(entry.identity - 2, raw, sizeof(raw));
}

long Mutator::drop(Entry& entry) {
    if (failure_)
        return failure_;
    if (!mounted_ || active_ || entry.linked)
        return -TU_EINVAL;
    uint32_t remaining;
    if (auto e = volume_.validate(entry, remaining))
        return e;
    while (entry.cluster) {
        Edit edit(*this);
        auto next = entry.cluster;
        // A bounded batch keeps huge file reclamation out of a single transaction.
        for (unsigned i = 0; i < 16 && next; ++i) {
            uint32_t following;
            if (auto e = volume_.link(next, following))
                return e;
            if (auto e = free_cluster(next))
                return e;
            next = following;
        }
        if (auto e = commit())
            return e;
        edit.published = true;
        entry.cluster = next;
    }
    entry.size = 0;
    return 0;
}

long Mutator::truncate(Entry& original, uint32_t size, uint64_t now, bool resident_boundary) {
    if (failure_)
        return failure_;
    if (!mounted_ || active_ || original.directory())
        return -TU_EINVAL;
    if (original.attributes & 1)
        return -TU_EACCES;
    if (resident_boundary && !writer_.prepare_pages)
        return -TU_EINVAL;
    const auto boundary = (size < original.size ? size : original.size) / 4096;
    uint32_t count;
    if (chain_.valid && chain_.identity == original.identity && chain_.first == original.cluster &&
        chain_.size == original.size)
        count = chain_.count;
    else if (auto e = volume_.validate(original, count))
        return e;
    const auto needed =
        uint32_t((uint64_t(size) + volume_.cluster_bytes_ - 1) / volume_.cluster_bytes_);
    if (needed > count && needed - count > free_)
        return -TU_ENOSPC;
    if (count < needed && original.size % volume_.cluster_bytes_) {
        Edit edit(*this);
        uint32_t cluster;
        if (auto e = cluster_at(original.cluster, original.size / volume_.cluster_bytes_, cluster))
            return e;
        const uint8_t zero[512]{};
        for (unsigned offset = original.size % volume_.cluster_bytes_;
             offset < volume_.cluster_bytes_;) {
            const unsigned amount =
                volume_.cluster_bytes_ - offset < 512 ? volume_.cluster_bytes_ - offset : 512;
            if (auto e = patch(volume_.address(cluster) + offset, zero, amount))
                return e;
            offset += amount;
        }
        if (auto e = commit())
            return e;
        edit.published = true;
    }
    while (count < needed) {
        Edit edit(*this);
        Entry node = original;
        uint32_t last = 0;
        if (count)
            if (auto e = cluster_at(node.cluster, count - 1, last))
                return e;
        const unsigned limit = 32768 / volume_.cluster_bytes_;
        const unsigned batch = limit ? (limit < 16 ? limit : 16) : 1;
        const unsigned target = needed - count < batch ? needed - count : batch;
        for (unsigned i = 0; i < target; ++i) {
            uint32_t added;
            if (auto e = allocate(added))
                return e;
            if (last) {
                if (auto e = set_fat(last, added))
                    return e;
            } else
                node.cluster = added;
            last = added;
        }
        count += target;
        node.size =
            uint64_t(count) * volume_.cluster_bytes_ < size ? count * volume_.cluster_bytes_ : size;
        if (auto e = store(node, now))
            return e;
        if (auto e = commit_resize(original, node,
                                   resident_boundary && original.size / 4096 == boundary))
            return e;
        edit.published = true;
        original = node;
        chain_ = {node.identity, node.cluster, node.size, count, last, true};
        cursor_ = {node.cluster, count - 1, last};
    }
    Edit edit(*this);
    Entry node = original, retired{};
    retired.linked = false;
    if (count > needed) {
        if (!needed) {
            retired.cluster = node.cluster;
            node.cluster = 0;
        } else {
            uint32_t last;
            if (auto e = cluster_at(node.cluster, needed - 1, last))
                return e;
            if (auto e = volume_.link(last, retired.cluster))
                return e;
            if (auto e = set_fat(last, 0x0fffffff))
                return e;
        }
    }
    // Clear bytes that become visible on extension, and the tail after shrink.
    const auto begin = size < original.size ? size : original.size;
    if (needed && begin % volume_.cluster_bytes_) {
        uint32_t cluster;
        if (auto e = cluster_at(node.cluster, begin / volume_.cluster_bytes_, cluster))
            return e;
        const uint8_t zero[512]{};
        for (unsigned offset = begin % volume_.cluster_bytes_; offset < volume_.cluster_bytes_;) {
            const unsigned amount =
                volume_.cluster_bytes_ - offset < 512 ? volume_.cluster_bytes_ - offset : 512;
            if (auto e = patch(volume_.address(cluster) + offset, zero, amount))
                return e;
            offset += amount;
        }
    }
    node.size = size;
    node.attributes |= 0x20;
    if (auto e = store(node, now))
        return e;
    if (auto e = commit_resize(original, node, resident_boundary && begin / 4096 == boundary))
        return e;
    edit.published = true;
    original = node;
    // End the current edit before recursively preparing reclamation batches.
    if (retired.cluster) {
        active_ = false;
        work_->used = 0;
        if (auto e = drop(retired))
            return fail(e);
    }
    return 0;
}

long Mutator::write(Entry& entry, uint64_t offset, const void* data, size_t bytes, uint64_t now,
                    bool synchronous, bool resident_boundary) {
    if (failure_)
        return failure_;
    if (!mounted_ || active_ || entry.directory() || (!data && bytes))
        return -TU_EINVAL;
    if (entry.attributes & 1)
        return -TU_EACCES;
    if (offset > UINT32_MAX || bytes > UINT32_MAX - offset || bytes > 65536)
        return -TU_EFBIG;
    if (!bytes)
        return 0;
    auto previous = cursor_;
    if (chain_.valid && chain_.identity == entry.identity && chain_.first == entry.cluster &&
        chain_.size == entry.size && chain_.count)
        previous = {entry.cluster, chain_.count - 1, chain_.last};
    const bool growing = offset + bytes > entry.size;
    if (growing)
        if (auto e = truncate(entry, uint32_t(offset + bytes), now, resident_boundary))
            return e;
    if (growing && previous.first == entry.cluster)
        cursor_ = previous; // Extension preserves every old link; resume near the append point.
    Edit edit(*this);
    Entry node = entry;
    const auto* input = static_cast<const uint8_t*>(data);
    size_t done = 0;
    while (done < bytes) {
        uint32_t cluster;
        if (auto e = cluster_at(node.cluster, uint32_t((offset + done) / volume_.cluster_bytes_),
                                cluster))
            return e;
        const auto within = (offset + done) % volume_.cluster_bytes_;
        const size_t amount = bytes - done < volume_.cluster_bytes_ - within
                                  ? bytes - done
                                  : volume_.cluster_bytes_ - within;
        if (auto e = patch(volume_.address(cluster) + within, input + done, amount))
            return e;
        done += amount;
    }
    node.attributes |= 0x20;
    if (auto e = store(node, now))
        return e;
    if (auto e = commit(growing || synchronous))
        return e;
    edit.published = true;
    entry = node;
    return long(bytes);
}
}

namespace kernel::fat32 {
long Mutator::add(Entry& parent, const char* name, Entry& node, uint64_t now) {
    uint16_t units[260];
    unsigned length;
    if (auto e = name_units(name, units, length))
        return e;
    if (!parent.directory() || !parent.linked)
        return -TU_ENOENT;
    // Always emit a canonical LFN plus a deterministic ASCII short alias. This
    // avoids locale-dependent OEM uppercasing and preserves exact UTF-8 spelling.
    uint32_t hash = 2166136261u;
    for (const char* c = name; *c; ++c)
        hash = (hash ^ uint8_t(*c)) * 16777619u;
    Volume::Cursor cursor;
    if (auto e = volume_.begin(parent, cursor))
        return e;
    auto clusters = cursor.remaining;
    // Each occupied slot represents at most one distinct name: an LFN needs
    // its own slot in addition to the short entry. Scan once for both names.
    const auto candidates = clusters * volume_.cluster_bytes_ / 32 + 1;
    auto* used = work_->alias_bits;
    for (unsigned i = 0; i < (candidates + 63) / 64; ++i)
        used[i] = 0;
    auto record_alias = [&](const char* text) {
        if (*text != 'T' && *text != 't')
            return;
        uint32_t value = 0;
        for (unsigned i = 1; i <= 7; ++i) {
            const unsigned c = uint8_t(text[i]);
            if (c >= '0' && c <= '9')
                value = value * 16 + c - '0';
            else if ((c | 32) >= 'a' && (c | 32) <= 'f')
                value = value * 16 + (c | 32) - 'a' + 10;
            else
                return;
        }
        if (text[8])
            return;
        const auto index = (value - hash) & 0x0fffffff;
        if (index < candidates)
            used[index / 64] |= uint64_t(1) << (index % 64);
    };
    Entry existing, requested;
    bool matched = false;
    for (;;) {
        const auto result = volume_.next(cursor, existing);
        if (result < 0)
            return result;
        if (!result)
            break;
        if (Volume::equal_name(name, existing.name) || Volume::equal_name(name, existing.alias)) {
            if (matched)
                return -TU_EIO;
            matched = true;
            requested = existing;
        }
        record_alias(existing.name);
        record_alias(existing.alias);
    }
    if (matched) {
        uint32_t count;
        if (auto e = volume_.validate(requested, count))
            return e;
        return -TU_EEXIST;
    }
    unsigned index = 0;
    while (index < candidates && (used[index / 64] & (uint64_t(1) << (index % 64))))
        ++index;
    if (index == candidates)
        return -TU_EIO;
    uint8_t raw[32]{};
    raw[0] = 'T';
    for (unsigned i = 0; i < 7; ++i)
        raw[1 + i] = "0123456789ABCDEF"[((hash + index) >> (4 * (6 - i))) & 15];
    raw[8] = raw[9] = raw[10] = ' ';
    const unsigned names = (length + 12) / 13, wanted = names + 1;
    uint64_t locations[21]{};
    unsigned run = 0;
    uint32_t start = 0;
    uint32_t cluster = parent.cluster, logical = 0, last = 0;
    bool end = false, available = false;
    while (logical < directory_slots) {
        if (!cluster) {
            if (auto e = allocate(cluster))
                return e;
            if (auto e = set_fat(last, cluster))
                return e;
            ++clusters;
        }
        for (unsigned within = 0; within < volume_.cluster_bytes_; within += 32, ++logical) {
            const auto location = volume_.address(cluster) + within;
            uint8_t first;
            if (auto e = read(location, &first, 1))
                return e;
            end |= !first;
            if (end || first == 0xe5) {
                if (!run)
                    start = logical;
                locations[run++] = location;
                if (run == wanted) {
                    available = true;
                    break;
                }
            } else
                run = 0;
        }
        if (available)
            break;
        last = cluster;
        if (auto e = volume_.link(cluster, cluster))
            return e;
    }
    if (!available)
        return -TU_ENOSPC;
    uint8_t checksum = 0;
    for (unsigned i = 0; i < 11; ++i)
        checksum = uint8_t((checksum >> 1) | (checksum << 7)) + raw[i];
    for (unsigned i = length; i < names * 13; ++i)
        units[i] = i == length ? 0 : 0xffff;
    constexpr unsigned positions[]{1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30};
    for (unsigned i = 0; i < names; ++i) {
        const unsigned ordinal = names - i;
        uint8_t record[32]{};
        record[0] = ordinal | (!i ? 0x40 : 0);
        record[11] = 0x0f;
        record[13] = checksum;
        for (unsigned j = 0; j < 13; ++j)
            p16(record + positions[j], units[(ordinal - 1) * 13 + j]);
        if (auto e = patch(locations[i], record, sizeof(record)))
            return e;
    }
    raw[11] = node.attributes;
    p16(raw + 20, node.cluster >> 16);
    p16(raw + 26, node.cluster);
    p32(raw + 28, node.size);
    stamp(raw, now, true);
    if (auto e = patch(locations[names], raw, sizeof(raw)))
        return e;
    // A consumed end marker needs a new one unless the chain ends exactly here.
    if (end && start + wanted < uint64_t(clusters) * volume_.cluster_bytes_ / 32 &&
        start + wanted < directory_slots) {
        uint64_t location;
        if (auto e = slot(parent, start + wanted, location))
            return e;
        const uint8_t zero = 0;
        if (auto e = patch(location, &zero, 1))
            return e;
    }
    node.identity = locations[names] + 2;
    node.directory_cluster = parent.cluster;
    node.short_slot = start + names;
    node.name_slots = wanted;
    node.linked = true;
    for (unsigned i = 0; (node.name[i] = name[i]); ++i) {
    }
    for (unsigned i = 0; i < 8; ++i)
        node.alias[i] = char(raw[i]);
    node.alias[8] = 0;
    return 0;
}

long Mutator::erase(const Entry& node) {
    if (node.identity < 2 || !node.linked || !node.name_slots || node.name_slots > 21 ||
        node.name_slots > node.short_slot + 1)
        return -TU_EINVAL;
    Entry parent;
    parent.cluster = node.directory_cluster;
    parent.attributes = 0x10;
    uint64_t short_location;
    if (auto e = slot(parent, node.short_slot, short_location))
        return e;
    if (short_location + 2 != node.identity)
        return -TU_EIO;
    uint8_t raw[32];
    if (auto e = read(short_location, raw, 32))
        return e;
    if (!raw[0] || raw[0] == 0xe5 || raw[11] == 0x0f || raw[11] & 8)
        return -TU_EIO;
    for (unsigned i = 0; i < node.name_slots; ++i) {
        uint64_t location;
        if (auto e = slot(parent, node.short_slot + 1 - node.name_slots + i, location))
            return e;
        const uint8_t deleted = 0xe5;
        if (auto e = patch(location, &deleted, 1))
            return e;
    }
    return 0;
}

long Mutator::empty(const Entry& directory) const {
    Volume::Cursor cursor;
    if (auto e = volume_.begin(directory, cursor))
        return e;
    Entry entry;
    const auto result = volume_.next(cursor, entry);
    return result > 0 ? -TU_ENOTEMPTY : result;
}

long Mutator::create(Entry& parent, const char* name, bool directory, uint64_t now, Entry& output) {
    if (failure_)
        return failure_;
    if (!mounted_ || active_)
        return -TU_EINVAL;
    Edit edit(*this);
    Entry node;
    node.attributes = directory ? 0x10 : 0x20;
    if (directory) {
        if (auto e = allocate(node.cluster))
            return e;
        uint8_t dots[64]{};
        for (unsigned offset = 0; offset < 64; offset += 32) {
            for (unsigned i = 0; i < 11; ++i)
                dots[offset + i] = ' ';
            dots[offset] = '.';
            if (offset)
                dots[offset + 1] = '.';
            dots[offset + 11] = 0x10;
            stamp(dots + offset, now, true);
        }
        p16(dots + 20, node.cluster >> 16);
        p16(dots + 26, node.cluster);
        const uint32_t up = parent.identity == 1 ? 0 : parent.cluster;
        p16(dots + 52, up >> 16);
        p16(dots + 58, up);
        if (auto e = patch(volume_.address(node.cluster), dots, sizeof(dots)))
            return e;
    }
    if (auto e = add(parent, name, node, now))
        return e;
    if (auto e = commit())
        return e;
    edit.published = true;
    output = node;
    return 0;
}

long Mutator::unlink(const Entry& parent, Entry& original, bool directory, uint64_t) {
    if (failure_)
        return failure_;
    if (!mounted_ || active_ || original.directory_cluster != parent.cluster ||
        original.identity == 1)
        return -TU_EINVAL;
    if (directory != original.directory())
        return directory ? -TU_ENOTDIR : -TU_EISDIR;
    if (original.attributes & 1)
        return -TU_EACCES;
    if (directory)
        if (auto e = empty(original))
            return e;
    Edit edit(*this);
    if (auto e = erase(original))
        return e;
    if (auto e = commit())
        return e;
    edit.published = true;
    original.linked = false;
    return 0;
}

long Mutator::rename(const Entry& from, Entry& original, Entry& to, const char* name,
                     Entry& replaced, uint64_t now) {
    if (failure_)
        return failure_;
    if (!mounted_ || active_ || original.directory_cluster != from.cluster ||
        original.identity == 1 || !to.linked)
        return -TU_EINVAL;
    if (original.attributes & 1)
        return -TU_EACCES;
    uint16_t units[260];
    unsigned length;
    if (auto e = name_units(name, units, length))
        return e;
    Entry victim;
    const auto found = volume_.lookup(to, name, victim);
    if (found && found != -TU_ENOENT)
        return found;
    const bool same = !found && victim.identity == original.identity;
    if (!found && !same) {
        if (victim.attributes & 1)
            return -TU_EACCES;
        if (victim.directory() != original.directory())
            return original.directory() ? -TU_ENOTDIR : -TU_EISDIR;
        if (victim.directory())
            if (auto e = empty(victim))
                return e;
    }
    if (original.directory()) {
        uint32_t ancestor = to.cluster, anchor = ancestor, power = 1, span = 0;
        for (unsigned visited = 0;; ++visited) {
            if (ancestor == original.cluster)
                return -TU_EINVAL;
            if (ancestor == volume_.root_)
                break;
            if (visited >= volume_.clusters_ || ancestor < 2 || ancestor >= volume_.clusters_ + 2)
                return -TU_EIO;
            uint8_t dotdot[32];
            if (auto e = read(volume_.address(ancestor) + 32, dotdot, 32))
                return e;
            if (dotdot[0] != '.' || dotdot[1] != '.' || dotdot[11] != 0x10)
                return -TU_EIO;
            const auto next = uint32_t(u16(dotdot + 20)) << 16 | u16(dotdot + 26);
            ancestor = next ? next : volume_.root_;
            if (ancestor == anchor)
                return -TU_EIO;
            if (++span == power) {
                anchor = ancestor;
                power *= 2;
                span = 0;
            }
        }
    }
    Edit edit(*this);
    Entry node = original;
    if (!found && !same)
        if (auto e = erase(victim))
            return e;
    if (auto e = erase(node))
        return e;
    if (auto e = add(to, name, node, now))
        return e;
    if (node.directory() && from.cluster != to.cluster) {
        const uint32_t parent = to.identity == 1 ? 0 : to.cluster;
        uint8_t dotdot[32];
        if (auto e = read(volume_.address(node.cluster) + 32, dotdot, 32))
            return e;
        p16(dotdot + 20, parent >> 16);
        p16(dotdot + 26, parent);
        if (auto e = patch(volume_.address(node.cluster) + 32, dotdot, 32))
            return e;
    }
    if (auto e = commit())
        return e;
    edit.published = true;
    original = node;
    if (!found && !same) {
        victim.linked = false;
        replaced = victim;
    } else
        replaced = {};
    return 0;
}
}
