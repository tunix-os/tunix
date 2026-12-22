// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "../proc/user_internal.hpp"
#include <kernel/record_locks.hpp>
#include <kernel/heap.hpp>
#include <new>
#include <kernel/vfs.hpp>
#include <kernel/vfs_nodes.hpp>

namespace kernel::vfs {
namespace {
constexpr uint64_t unlimited = UINT64_MAX;

struct Range {
    uint64_t first, end; // Half-open. unlimited extends through future writes.
    int16_t type;
};
}

struct RecordRange {
    Files* files;
    Node* node;
    RecordOwner owner;
    Range range;
    RecordRange* node_next = nullptr;
    RecordRange** node_link = nullptr;
    RecordRange* files_next = nullptr;
    RecordRange** files_link = nullptr;
};

struct RecordChannel {
    thread::WaitQueue queue;
    size_t users = 0, deliveries = 0;
    uint64_t sequence = 0;
    RecordWaiter* waiters = nullptr;
    RecordChannel* pending_next = nullptr;
    RecordChannel** pending_link = nullptr;
};

struct RecordWaiter {
    Files* files;
    Node* node;
    RecordOwner owner;
    Range range;
    RecordChannel* channel = nullptr;
    RecordWaiter* files_next = nullptr;
    RecordWaiter** files_link = nullptr;
    RecordWaiter* channel_next = nullptr;
    RecordWaiter** channel_link = nullptr;
};

namespace {
SpinLock gate;
RecordChannel* pending_notifications;

template <class T> void prepend(T* item, T*& list, T* T::* next, T** T::* link) {
    item->*next = list;
    if (list)
        list->*link = &(item->*next);
    item->*link = &list;
    list = item;
}

template <class T> void detach(T* item, T* T::* next, T** T::* link) {
    auto* following = item->*next;
    auto** previous = item->*link;
    *previous = following;
    if (following)
        following->*link = previous;
    item->*link = nullptr;
}

struct RangeBatch {
    RecordRange* head = nullptr;
    size_t count = 0;

    ~RangeBatch() {
        while (auto* item = take())
            memory::deallocate(item);
    }

    void add(RecordRange& item) {
        item.node_next = head;
        head = &item;
        ++count;
    }

    RecordRange* take() {
        auto* item = head;
        if (item) {
            head = item->node_next;
            --count;
        }
        return item;
    }

    bool grow(size_t minimum) {
        while (count < minimum) {
            auto* storage = memory::allocate(sizeof(RecordRange), alignof(RecordRange));
            if (!storage)
                return false;
            add(*new (storage) RecordRange{});
        }
        return true;
    }
};

RecordRange* retired_ranges;

// Membership and delivery pins both protect queue storage. The last waiter
// detaches the channel from the inode before returning its own stack record.
void free_channel(RecordChannel* channel) {
    if (channel) {
        channel->~RecordChannel();
        memory::deallocate(channel);
    }
}

struct ChannelReserve {
    RecordChannel* value = nullptr;

    ~ChannelReserve() {
        free_channel(value);
    }

    bool grow() {
        auto* storage = memory::allocate(sizeof(RecordChannel), alignof(RecordChannel));
        if (!storage)
            return false;
        value = new (storage) RecordChannel{};
        return true;
    }
};

void charge(Files& files) {
    __atomic_add_fetch(&files.record_activity, size_t(1), __ATOMIC_RELEASE);
}

void uncharge(Files& files) {
    __atomic_sub_fetch(&files.record_activity, size_t(1), __ATOMIC_RELEASE);
}

void subscribe(RecordWaiter& request, ChannelReserve& spare) {
    auto*& current = request.node->record_channel;
    if (!current) {
        current = spare.value;
        spare.value = nullptr;
    }
    request.channel = current;
    ++current->users;
    charge(*request.files);
    prepend(&request, request.files->record_waiters, &RecordWaiter::files_next,
            &RecordWaiter::files_link);
    prepend(&request, current->waiters, &RecordWaiter::channel_next, &RecordWaiter::channel_link);
}

RecordChannel* unsubscribe(RecordWaiter& request) {
    auto& channel = *request.channel;
    detach(&request, &RecordWaiter::files_next, &RecordWaiter::files_link);
    detach(&request, &RecordWaiter::channel_next, &RecordWaiter::channel_link);
    uncharge(*request.files);
    if (--channel.users)
        return nullptr;
    if (channel.pending_link)
        detach(&channel, &RecordChannel::pending_next, &RecordChannel::pending_link);
    request.node->record_channel = nullptr;
    return channel.deliveries ? nullptr : &channel;
}

bool publish_change(Node* node) {
    auto* channel = node->record_channel;
    if (!channel)
        return false;
    __atomic_add_fetch(&channel->sequence, uint64_t(1), __ATOMIC_RELEASE);
    if (!channel->pending_link)
        prepend(channel, pending_notifications, &RecordChannel::pending_next,
                &RecordChannel::pending_link);
    return true;
}

void retire(RecordRange& record) {
    detach(&record, &RecordRange::node_next, &RecordRange::node_link);
    detach(&record, &RecordRange::files_next, &RecordRange::files_link);
    uncharge(*record.files);
}

void defer_free(RecordRange& record) {
    retire(record);
    record.node_next = retired_ranges;
    retired_ranges = &record;
}

void insert(RecordRange& record, const RecordRange& value) {
    record = value;
    prepend(&record, record.node->record_head, &RecordRange::node_next, &RecordRange::node_link);
    prepend(&record, record.files->record_ranges, &RecordRange::files_next,
            &RecordRange::files_link);
    charge(*record.files);
}

const RecordRange* blocker(Node* node, RecordOwner owner, const Range& range) {
    for (auto* record = node->record_head; record; record = record->node_next)
        if (record->owner.identity != owner.identity && record->range.first < range.end &&
            range.first < record->range.end &&
            (record->range.type == TU_F_WRLCK || range.type == TU_F_WRLCK))
            return record;
    return nullptr;
}

bool deadlock(const RecordWaiter& caller, const RecordRange& first) {
    // Follow selected blockers as Linux does. This bounds time under the
    // admission gate independently of the number of enrolled waiters.
    constexpr unsigned maximum_steps = 10;
    auto* current = &first;
    for (unsigned i = 0; i <= maximum_steps; ++i) {
        if (current->owner.identity == caller.owner.identity)
            return true;
        auto* waiter = current->files->record_waiters;
        while (waiter && waiter->owner.identity != current->owner.identity)
            waiter = waiter->files_next;
        if (!waiter)
            return false;
        current = blocker(waiter->node, waiter->owner, waiter->range);
        if (!current)
            return false;
    }
    return false;
}

// A positive result asks the caller to acquire spare records outside both
// spinlocks and retry against the current descriptor/ranges. Fully covered
// records can fund the same transaction without additional memory.
long update(Files& files, Node& node, RecordOwner owner, Range range, RangeBatch& spare) {
    const auto belongs = [&](const RecordRange& record) {
        return record.owner.identity == owner.identity;
    };
    if (range.type != TU_F_UNLCK) {
        // Existing ranges of this owner are disjoint and already coalesced.
        for (auto* record = node.record_head; record; record = record->node_next) {
            if (belongs(*record) && record->range.type == range.type &&
                record->range.first <= range.end && range.first <= record->range.end) {
                if (record->range.first < range.first)
                    range.first = record->range.first;
                if (record->range.end > range.end)
                    range.end = record->range.end;
            }
        }
    }
    const auto overlaps = [&](const RecordRange& record) {
        return belongs(record) && record.range.first < range.end && range.first < record.range.end;
    };
    const auto contained = [&](const RecordRange& record) {
        return record.range.first >= range.first && record.range.end <= range.end;
    };
    size_t reusable = 0, needed = range.type != TU_F_UNLCK;
    for (auto* record = node.record_head; record; record = record->node_next) {
        if (!overlaps(*record))
            continue;
        reusable += contained(*record);
        needed += record->range.first < range.first && record->range.end > range.end;
    }
    if (needed > spare.count + reusable)
        return long(needed - reusable);

    RecordRange suffix{};
    for (auto* record = node.record_head; record;) {
        auto& current = *record;
        record = current.node_next;
        if (!overlaps(current))
            continue;
        if (contained(current)) {
            retire(current);
            spare.add(current);
        } else if (current.range.first < range.first) {
            if (current.range.end > range.end) {
                suffix = current;
                suffix.range.first = range.end;
            }
            current.range.end = range.first;
        } else {
            current.range.first = range.end;
        }
    }
    if (suffix.node)
        insert(*spare.take(), suffix);
    if (range.type != TU_F_UNLCK)
        insert(*spare.take(), {&files, &node, owner, range});
    return 0;
}

long normalize(File& file, const tunix_flock& request, Range& range) {
    int64_t base = 0;
    if (request.whence == TU_SEEK_CUR) {
        if (!position_begin(file, base))
            return -TU_EINTR;
        position_end(file, base);
    } else if (request.whence == TU_SEEK_END) {
        tunix_stat status{};
        stat(file, status);
        base = status.st_size;
    } else if (request.whence != TU_SEEK_SET) {
        return -TU_EINVAL;
    }
    int64_t start;
    if (__builtin_add_overflow(base, request.start, &start))
        return -TU_EOVERFLOW;
    if (start < 0)
        return -TU_EINVAL;
    uint64_t end = unlimited;
    if (request.length > 0) {
        end = uint64_t(start) + uint64_t(request.length);
        if (end > uint64_t(INT64_MAX) + 1)
            return -TU_EOVERFLOW;
        if (end == uint64_t(INT64_MAX) + 1)
            end = unlimited;
    } else if (request.length < 0) {
        end = uint64_t(start);
        if (__builtin_add_overflow(start, request.length, &start) || start < 0)
            return -TU_EINVAL;
    }
    range = {uint64_t(start), end, request.type};
    return 0;
}
}

long record_lock(Files& files, int fd, File& file, RecordOwner owner, int command,
                 tunix_flock& request) {
    if (!file.node || (file.node->mode & TU_S_IFMT) != TU_S_IFREG)
        return -TU_EINVAL;
    const auto type = request.type;
    const auto mode = __atomic_load_n(&file.flags, __ATOMIC_ACQUIRE) & TU_O_ACCMODE;
    const bool query = command == TU_F_GETLK;
    if ((type != TU_F_RDLCK && type != TU_F_WRLCK && type != TU_F_UNLCK) ||
        (query && type == TU_F_UNLCK))
        return -TU_EINVAL;
    if (!query && ((type == TU_F_WRLCK && mode == TU_O_RDONLY) ||
                   (type == TU_F_RDLCK && mode == TU_O_WRONLY)))
        return -TU_EBADF;
    const uint64_t rights =
        query || type == TU_F_UNLCK
            ? TU_RIGHT_LOCK
            : TU_RIGHT_LOCK | (type == TU_F_WRLCK ? TU_RIGHT_WRITE : TU_RIGHT_READ);
    RecordWaiter caller{&files, file.node, owner, {}};
    if (auto error = normalize(file, request, caller.range))
        return error;
    RangeBatch spare;
    ChannelReserve channel_spare;
    for (;;) {
        uint64_t observed = 0;
        long needed = 0;
        bool notify = false, need_channel = false, waiting = false;
        {
            // Slot replacement and lock admission share this order. No wait
            // or backend call runs under either spinlock.
            LockedIrq descriptors(files.lock);
            const auto* entry = files.lookup(fd);
            if (!entry || entry->file != &file)
                return -TU_EBADF;
            if ((entry->rights & rights) != rights)
                return -TU_EPERM;
            LockedIrq locked(gate);
            const auto* other =
                type == TU_F_UNLCK ? nullptr : blocker(file.node, owner, caller.range);
            if (query) {
                if (other) {
                    const auto& r = other->range;
                    request = {r.type,
                               TU_SEEK_SET,
                               0,
                               int64_t(r.first),
                               r.end == unlimited ? 0 : int64_t(r.end - r.first),
                               other->owner.pid,
                               0};
                } else {
                    request.type = TU_F_UNLCK;
                }
                return 0;
            }
            if (!other) {
                needed = update(files, *file.node, owner, caller.range, spare);
                notify = !needed && publish_change(file.node);
            } else if (command != TU_F_SETLKW) {
                return -TU_EAGAIN;
            } else if (deadlock(caller, *other)) {
                return -TU_EDEADLK;
            } else if (!file.node->record_channel && !channel_spare.value) {
                need_channel = true;
            } else {
                subscribe(caller, channel_spare);
                observed = __atomic_load_n(&caller.channel->sequence, __ATOMIC_RELAXED);
                waiting = true;
            }
        }
        if (needed || need_channel) {
            if (needed ? !spare.grow(needed) : !channel_spare.grow())
                return -TU_ENOLCK;
            continue;
        }
        if (!waiting) {
            if (notify)
                record_notify();
            return 0;
        }

        struct Sample {
            RecordChannel& channel;
            uint64_t observed;
        } sample{*caller.channel, observed};

        thread::WaitResult result;
        {
            user::InterruptWait interrupt(sample.channel.queue);
            result = sample.channel.queue.wait(
                [](void* context) {
                    auto& s = *static_cast<Sample*>(context);
                    return __atomic_load_n(&s.channel.sequence, __ATOMIC_ACQUIRE) != s.observed;
                },
                &sample, UINT64_MAX, true);
        }
        RecordChannel* retired;
        {
            LockedIrq locked(gate);
            retired = unsubscribe(caller);
        }
        free_channel(retired);
        if (result != thread::WaitResult::ready)
            return -TU_EINTR;
    }
}

bool record_close(Files& files, File* file) {
    if (!file || !file->node || !__atomic_load_n(&files.record_activity, __ATOMIC_ACQUIRE))
        return false;
    LockedIrq locked(gate);
    bool notify = false;
    for (auto* range = file->node->record_head; range;) {
        auto& record = *range;
        range = record.node_next;
        if (record.files == &files) {
            defer_free(record);
            notify = true;
        }
    }
    if (auto* channel = file->node->record_channel) {
        for (auto* waiter = channel->waiters; !notify && waiter; waiter = waiter->channel_next)
            notify = waiter->files == &files;
        if (notify)
            publish_change(file->node);
    }
    return notify;
}

void record_notify() {
    RecordRange* ranges;
    {
        LockedIrq locked(gate);
        ranges = retired_ranges;
        retired_ranges = nullptr;
    }
    while (ranges) {
        auto* next = ranges->node_next;
        memory::deallocate(ranges);
        ranges = next;
    }

    for (;;) {
        RecordChannel* channel;
        {
            LockedIrq locked(gate);
            channel = pending_notifications;
            if (!channel)
                return;
            detach(channel, &RecordChannel::pending_next, &RecordChannel::pending_link);
            ++channel->deliveries;
        }
        channel->queue.wake_all();
        bool reclaim;
        {
            LockedIrq locked(gate);
            reclaim = !--channel->deliveries && !channel->users;
        }
        if (reclaim)
            free_channel(channel);
    }
}

void record_exit(Files& files, RecordOwner owner) {
    if (!__atomic_load_n(&files.record_activity, __ATOMIC_ACQUIRE))
        return;
    bool retired = false;
    {
        LockedIrq locked(gate);
        for (auto* range = files.record_ranges; range;) {
            auto& record = *range;
            range = record.files_next;
            if (record.owner.identity == owner.identity) {
                publish_change(record.node);
                defer_free(record);
                retired = true;
            }
        }
    }
    if (retired)
        record_notify();
}

void record_exec(Files& old, Files& replacement, RecordOwner owner, bool closed_exec) {
    if (!__atomic_load_n(&old.record_activity, __ATOMIC_ACQUIRE))
        return;
    bool retired = false;
    {
        LockedIrq descriptors(old.lock);
        LockedIrq locked(gate);
        for (auto* range = old.record_ranges; range;) {
            auto& record = *range;
            range = record.files_next;
            if (record.owner.identity != owner.identity)
                continue;
            // Secure exec already stripped CLOEXEC from the shadow table.
            // Ordinary exec calls close_exec after publishing its new table.
            bool released = false;
            if (closed_exec)
                for (auto i = old.find(0, true); i < max_descriptors; i = old.find(i + 1, true)) {
                    const auto& entry = *old.lookup(i);
                    if (entry.close_on_exec && entry.file && entry.file->node == record.node) {
                        released = true;
                        break;
                    }
                }
            if (!released) {
                // An independently shared table may have changed after the
                // snapshot. Only migrate locks with backing in the new table.
                released = true;
                for (auto i = replacement.find(0, true); i < max_descriptors;
                     i = replacement.find(i + 1, true)) {
                    const auto* file = replacement.lookup(i)->file;
                    if (file && file->node == record.node) {
                        released = false;
                        break;
                    }
                }
            }
            if (released) {
                publish_change(record.node);
                defer_free(record);
                retired = true;
            } else {
                detach(&record, &RecordRange::files_next, &RecordRange::files_link);
                uncharge(*record.files);
                record.files = &replacement;
                prepend(&record, replacement.record_ranges, &RecordRange::files_next,
                        &RecordRange::files_link);
                charge(replacement);
            }
        }
    }
    if (retired)
        record_notify();
}
}
