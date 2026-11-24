#include "../proc/user_internal.hpp"
#include <kernel/record_locks.hpp>
#include <kernel/vfs.hpp>
#include <kernel/vfs_nodes.hpp>

namespace kernel::vfs {
namespace {
constexpr unsigned lock_capacity = 2048;
constexpr unsigned wait_capacity = 128;
constexpr uint64_t unlimited = UINT64_MAX;

struct Range {
    uint64_t first, end; // Half-open. unlimited extends through future writes.
    int16_t type;
};

struct Record {
    Files* files;
    Node* node;
    RecordOwner owner;
    Range range;
    uint16_t previous = 0, next = 0;
};

// Only contended inodes need a wait channel. Slots have permanent queue
// storage; a delivery pin prevents reuse until wake_all returns.
struct Channel {
    thread::WaitQueue queue;
    unsigned users = 0, deliveries = 0;
    uint64_t sequence = 0;
};
Channel channels[wait_capacity];
uint64_t pending[wait_capacity / 64]{};

struct Waiter {
    Files* files;
    Node* node;
    RecordOwner owner;
    Range range;
    Waiter* next = nullptr;
    Channel* channel = nullptr;
};

SpinLock gate;

// The active prefix grows with actual demand. Most filesystems only carry
// a few simultaneous locks, so a lookup need not scan the capacity reserve.
struct Registry {
    Record slots[lock_capacity]{};
    unsigned limit = 0, count = 0;
    uint64_t allocated[lock_capacity / 64]{};

    Record* begin() {
        return slots;
    }

    Record* end() {
        return slots + limit;
    }
};

Registry records;
Waiter* waiters;
unsigned waiting;
Channel* subscribe(Node& node) {
    if (node.record_channel) {
        auto& ch = channels[node.record_channel - 1];
        ++ch.users;
        return &ch;
    }
    for (unsigned i = 0; i < wait_capacity; ++i) {
        auto& ch = channels[i];
        if (!ch.users && !ch.deliveries) {
            node.record_channel = i + 1;
            ch.users = 1;
            return &ch;
        }
    }
    return nullptr;
}

void unsubscribe(Node& node) {
    const unsigned index = node.record_channel - 1;
    if (!--channels[index].users) {
        pending[index / 64] &= ~(uint64_t(1) << (index % 64));
        node.record_channel = 0;
    }
}

bool publish_change(Node* node) {
    if (!node->record_channel)
        return false;
    const unsigned index = node->record_channel - 1;
    __atomic_add_fetch(&channels[index].sequence, uint64_t(1), __ATOMIC_RELEASE);
    pending[index / 64] |= uint64_t(1) << (index % 64);
    return true;
}

// The registry gate serializes charges. The descriptor close fast path only
// samples the counter, and same-table admission also holds Files::lock.
void charge(Files& files) {
    __atomic_add_fetch(&files.record_activity, 1u, __ATOMIC_RELEASE);
}

void uncharge(Files& files) {
    __atomic_sub_fetch(&files.record_activity, 1u, __ATOMIC_RELEASE);
}

void retire(Record& record) {
    if (record.previous)
        records.slots[record.previous - 1].next = record.next;
    else
        record.node->record_head = record.next;
    if (record.next)
        records.slots[record.next - 1].previous = record.previous;
    const unsigned offset = unsigned(&record - records.slots);
    records.allocated[offset / 64] &= ~(uint64_t(1) << (offset % 64));
    --records.count;
    uncharge(*record.files);
    record = {};
    while (records.limit && !records.slots[records.limit - 1].node)
        --records.limit;
}

bool conflicts(const Record& record, Node* node, RecordOwner owner, const Range& range) {
    return record.node == node && record.owner.identity != owner.identity &&
           record.range.first < range.end && range.first < record.range.end &&
           (record.range.type == TU_F_WRLCK || range.type == TU_F_WRLCK);
}

const Record* blocker(Node* node, RecordOwner owner, const Range& range) {
    for (unsigned id = node->record_head; id;) {
        const auto& record = records.slots[id - 1];
        if (conflicts(record, node, owner, range))
            return &record;
        id = record.next;
    }
    return nullptr;
}

bool deadlock(const Waiter& caller) {
    uint64_t seen[wait_capacity + 1]{caller.owner.identity};
    unsigned head = 0, count = 1;
    // Each visited owner has an active wait. Owners with no waits end a path.
    while (head < count) {
        const auto owner = seen[head++];
        for (auto* waiter = waiters; waiter; waiter = waiter->next) {
            if (waiter->owner.identity != owner)
                continue;
            for (unsigned id = waiter->node->record_head; id;) {
                const auto& other = records.slots[id - 1];
                id = other.next;
                if (!conflicts(other, waiter->node, waiter->owner, waiter->range))
                    continue;
                const auto identity = other.owner.identity;
                if (identity == caller.owner.identity)
                    return true;
                bool blocked = false;
                for (auto* pending = waiters; pending; pending = pending->next)
                    blocked |= pending->owner.identity == identity;
                if (!blocked)
                    continue;
                unsigned i = 0;
                while (i < count && seen[i] != identity)
                    ++i;
                if (i == count)
                    seen[count++] = identity;
            }
        }
    }
    return false;
}

long update(Files& files, Node& node, RecordOwner owner, Range range) {
    const auto belongs = [&](const Record& record) {
        return record.node == &node && record.owner.identity == owner.identity;
    };
    if (range.type != TU_F_UNLCK) {
        // Existing ranges of this owner are disjoint and already coalesced.
        for (unsigned id = node.record_head; id;) {
            const auto& record = records.slots[id - 1];
            id = record.next;
            if (belongs(record) && record.range.type == range.type &&
                record.range.first <= range.end && range.first <= record.range.end) {
                if (record.range.first < range.first)
                    range.first = record.range.first;
                if (record.range.end > range.end)
                    range.end = record.range.end;
            }
        }
    }
    const auto overlaps = [&](const Record& record) {
        return belongs(record) && record.range.first < range.end && range.first < record.range.end;
    };
    const auto contained = [&](const Record& record) {
        return record.range.first >= range.first && record.range.end <= range.end;
    };
    unsigned available = lock_capacity - records.count;
    unsigned needed = range.type != TU_F_UNLCK;
    for (unsigned id = node.record_head; id;) {
        const auto& record = records.slots[id - 1];
        id = record.next;
        available += overlaps(record) && contained(record);
        needed +=
            overlaps(record) && record.range.first < range.first && record.range.end > range.end;
    }
    if (needed > available)
        return -TU_ENOLCK;
    auto insert = [](const Record& value) {
        unsigned word = 0;
        while (records.allocated[word] == UINT64_MAX)
            ++word; // Admission reserved capacity for this edit under the gate.
        const unsigned bit = __builtin_ctzll(~records.allocated[word]);
        const unsigned id = 64 * word + bit + 1;
        records.allocated[word] |= uint64_t(1) << bit;
        if (id > records.limit)
            records.limit = id;
        ++records.count;
        auto& slot = records.slots[id - 1];
        slot = value;
        slot.previous = 0;
        slot.next = value.node->record_head;
        if (slot.next)
            records.slots[slot.next - 1].previous = id;
        value.node->record_head = id;
        charge(*value.files);
    };
    Record suffix{};
    for (unsigned id = node.record_head; id;) {
        auto& record = records.slots[id - 1];
        id = record.next; // Save before retirement clears the links.
        if (!overlaps(record))
            continue;
        if (contained(record)) {
            retire(record);
        } else if (record.range.first < range.first) {
            if (record.range.end > range.end) {
                suffix = record;
                suffix.range.first = range.end;
            }
            record.range.end = range.first;
        } else {
            record.range.first = range.end;
        }
    }
    if (suffix.node)
        insert(suffix);
    if (range.type != TU_F_UNLCK)
        insert({&files, &node, owner, range});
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
    Waiter caller{&files, file.node, owner, {}};
    if (auto error = normalize(file, request, caller.range))
        return error;
    for (;;) {
        uint64_t observed = 0;
        long applied = 1;
        bool notify = false;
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
                applied = update(files, *file.node, owner, caller.range);
                notify = !applied && publish_change(file.node);
            } else if (command != TU_F_SETLKW)
                return -TU_EAGAIN;
            else {
                if (waiting == wait_capacity)
                    return -TU_ENOLCK;
                caller.channel = subscribe(*file.node);
                if (!caller.channel)
                    return -TU_ENOLCK;
                charge(files);
                caller.next = waiters;
                waiters = &caller;
                ++waiting;
                if (deadlock(caller)) {
                    waiters = caller.next;
                    --waiting;
                    uncharge(files);
                    unsubscribe(*file.node);
                    return -TU_EDEADLK;
                }
                observed = __atomic_load_n(&caller.channel->sequence, __ATOMIC_RELAXED);
            }
        }
        if (applied <= 0) {
            if (notify)
                record_notify();
            return applied;
        }
        struct Sample { Channel& channel; uint64_t observed; } sample{*caller.channel, observed};
        thread::WaitResult result;
        {
            user::InterruptWait interrupt(sample.channel.queue);
            result = sample.channel.queue.wait([](void* context) {
                auto& s = *static_cast<Sample*>(context);
                return __atomic_load_n(&s.channel.sequence, __ATOMIC_ACQUIRE) != s.observed;
            }, &sample, UINT64_MAX, true);
        }
        {
            LockedIrq locked(gate);
            auto** link = &waiters;
            while (*link != &caller)
                link = &(*link)->next;
            *link = caller.next;
            unsubscribe(*file.node);
            --waiting;
            uncharge(files);
        }
        if (result != thread::WaitResult::ready)
            return -TU_EINTR;
    }
}

bool record_close(Files& files, File* file) {
    if (!file || !file->node || !__atomic_load_n(&files.record_activity, __ATOMIC_ACQUIRE))
        return false;
    LockedIrq locked(gate);
    bool notify = false;
    for (unsigned id = file->node->record_head; id;) {
        auto& record = records.slots[id - 1];
        id = record.next;
        if (record.files == &files) {
            retire(record);
            notify = true;
        }
    }
    for (auto* waiter = waiters; !notify && waiter; waiter = waiter->next)
        notify = waiter->files == &files && waiter->node == file->node;
    return notify && publish_change(file->node);
}

void record_notify() {
    for (unsigned word = 0; word < wait_capacity / 64; ++word) {
        uint64_t mask;
        {
            LockedIrq locked(gate);
            mask = pending[word];
        }
        while (mask) {
            const unsigned bit = __builtin_ctzll(mask);
            const auto flag = uint64_t(1) << bit;
            mask &= ~flag;
            auto& ch = channels[word * 64 + bit];
            {
                LockedIrq locked(gate);
                if (!(pending[word] & flag))
                    continue;
                pending[word] &= ~flag;
                ++ch.deliveries;
            }
            ch.queue.wake_all();
            LockedIrq locked(gate);
            --ch.deliveries;
        }
    }
}

void record_exit(Files& files, RecordOwner owner) {
    if (!__atomic_load_n(&files.record_activity, __ATOMIC_ACQUIRE))
        return;
    bool retired = false;
    {
        LockedIrq locked(gate);
        for (auto& record : records)
            if (record.owner.identity == owner.identity) {
                retired |= publish_change(record.node);
                retire(record);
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
        for (auto& record : records) {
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
                retired |= publish_change(record.node);
                retire(record);
            } else {
                uncharge(*record.files);
                record.files = &replacement;
                charge(replacement);
            }
        }
    }
    if (retired)
        record_notify();
}
}
