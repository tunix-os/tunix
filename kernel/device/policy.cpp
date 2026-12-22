// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "policy.hpp"
#include "../proc/user_internal.hpp"

namespace kernel::devtree {
uint64_t reload_pending;

namespace {
Image* current;
uint64_t owner, processed;
bool reload_waiter;
long reload_result;
constinit thread::WaitQueue completion;
constinit thread::Mutex publication;

void release(Image* image) {
    if (image && !__atomic_sub_fetch(&image->references, 1u, __ATOMIC_ACQ_REL)) {
        image->~Image();
        memory::deallocate(image);
    }
}

bool matches(const tunix_device_control& r) {
    return !changes && catalog.sequence() == r.sequence && reload_pending == r.reload;
}

void finish_reload(long result) {
    reload_pending = 0;
    reload_result = result;
}

long commit(user::Process& p, const tunix_device_control& r) {
    {
        LockedIrq guard(lock);
        if (!matches(r))
            return -TU_EAGAIN;
        if (r.count != catalog.count())
            return -TU_EINVAL;
    }
    auto* storage = memory::allocate(sizeof(Image), alignof(Image));
    if (!storage)
        return -TU_ENOMEM;
    auto* image = new (storage) Image{};
    bool settled = true;
    long result = image->prepare(p, r, settled);
    // Serialize just the swap and the resulting name events. Device
    // snapshots, lookups, IRQ publication and private preparation stay
    // independent of potentially slow notification fan-out.
    if (!result && !publication.lock())
        result = -TU_EINTR;
    if (!result) {
        const auto* published = image;
        {
            LockedIrq guard(lock);
            if (owner != p.incarnation || __atomic_load_n(&p.dying, __ATOMIC_ACQUIRE))
                result = -TU_ECONNRESET;
            else if (!matches(r))
                result = -TU_EAGAIN;
            else {
                auto* retired = current;
                current = image;
                image = retired;
                if (settled)
                    processed = r.sequence;
                if (r.reload)
                    finish_reload(0);
            }
        }
        if (!result)
            notify_names(image, *published);
        publication.unlock();
    }
    release(image);
    if (!result) {
        completion.wake_all();
        grow_journal();
    }
    return result;
}

// A reload is one request, never a stream of automatic retries. An interrupted
// administrator leaves the original request pending until its owner answers.
long reload() {
    {
        LockedIrq guard(lock);
        if (!owner)
            return -TU_ENOTCONN;
        if (reload_waiter || reload_pending)
            return -TU_EBUSY;
        if (catalog.sequence() == UINT64_MAX)
            return -TU_EOVERFLOW;
        reload_waiter = true;
        reload_pending = catalog.reload();
    }
    wake();
    user::InterruptWait registration(completion);
    completion.wait(
        [](void*) {
            LockedIrq guard(lock);
            return !reload_pending;
        },
        nullptr, UINT64_MAX, true);
    LockedIrq guard(lock);
    reload_waiter = false;
    return reload_pending ? -TU_EINTR : reload_result;
}

long settle() {
    struct Target {
        uint64_t service, sequence;
    } target;

    {
        LockedIrq guard(lock);
        if (!owner)
            return -TU_ENOTCONN;
        target = {owner, catalog.sequence()};
    }
    user::InterruptWait registration(completion);
    const auto result = completion.wait(
        [](void* context) {
            auto& t = *static_cast<Target*>(context);
            LockedIrq guard(lock);
            return owner != t.service || processed >= t.sequence;
        },
        &target, UINT64_MAX, true);
    LockedIrq guard(lock);
    if (owner != target.service)
        return -TU_ECONNRESET;
    return result == thread::WaitResult::ready ? 0 : -TU_EINTR;
}

long settings(user::Process& p, const tunix_device_control& r) {
    View view;
    const auto* row = view.get() ? view.get()->find(r.sequence) : nullptr;
    {
        LockedIrq guard(lock);
        if (!catalog.find(r.sequence))
            return -TU_ENODEV;
    }
    if (!row)
        return -TU_EAGAIN;
    return user::copy_to(*p.space, r.data, &row->rule, sizeof(row->rule)) ? 0 : -TU_EFAULT;
}
}

View::View() {
    LockedIrq guard(lock);
    image_ = current;
    if (image_)
        __atomic_add_fetch(&image_->references, 1u, __ATOMIC_RELAXED);
}

View::~View() {
    release(image_);
}

size_t Image::start(uint64_t id) const {
    size_t lo = 0, hi = rows.size;
    while (lo < hi) {
        const auto mid = lo + (hi - lo) / 2;
        if (rows[mid].rule.id < id)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo;
}

const Row* Image::find(uint64_t id) const {
    const size_t i = start(id);
    return i < rows.size && rows[i].rule.id == id ? &rows[i] : nullptr;
}

const Row* Image::lookup(Directory dir, const char* name) const {
    size_t lo = 0, hi = names.size;
    while (lo < hi) {
        const auto mid = lo + (hi - lo) / 2;
        const auto& item = names[mid];
        const auto cmp = item.compare(dir, name);
        if (cmp == 0)
            return *item.row->name(dir) ? item.row : nullptr;
        if (cmp < 0)
            lo = mid + 1;
        else
            hi = mid;
    }
    return nullptr;
}

long Image::prepare(user::Process& p, const tunix_device_control& r, bool& settled) {
    using namespace task_resource;
    // Membership was checked before allocation. Even a signed provider may
    // neither invent a device nor publish an incomplete policy generation.
    if (r.count > (SIZE_MAX - sizeof(Image)) / sizeof(Row) ||
        r.count > (UINTPTR_MAX - r.data) / sizeof(tunix_device_rule))
        return -TU_EINVAL;
    if (reserve(row_charge, Kind::metadata, Origin::user, sizeof(Image) + sizeof(Row) * r.count) !=
            Error::none ||
        (r.count && !rows.allocate(r.count)))
        return -TU_ENOMEM;
    // One row can have at most one path in each directory. The row size
    // check above also bounds the number of entries and index bytes.
    static_assert(sizeof(Row) >= unsigned(Directory::count) * sizeof(Name));
    size_t count = 0;
    uint64_t last = 0;
    for (auto& row : rows) {
        auto& rule = row.rule;
        const auto at = r.data + size_t(&row - rows.data) * sizeof(rule);
        if (!user::copy_from(*p.space, &rule, at, sizeof(rule)))
            return -TU_EFAULT;
        tunix_device_record record;
        {
            LockedIrq guard(lock);
            if (!matches(r))
                return -TU_EAGAIN;
            const auto* item = catalog.after(last);
            if (!item)
                return -TU_EINVAL;
            record = item->record;
        }
        if (!row.prepare(record))
            return -TU_EINVAL;
        last = record.id;
        if (record.kind == TU_DEV_DISK && !(record.flags & (TU_DEV_F_SCANNED | TU_DEV_F_BUSY)))
            settled = false;
        row.each_name([&](Directory, const char*) { ++count; });
    }
    if (count) {
        if (reserve(name_charge, Kind::metadata, Origin::user, count * sizeof(Name)) !=
                Error::none ||
            !names.allocate(count))
            return -TU_ENOMEM;
        size_t i = 0;
        for (auto& row : rows)
            row.each_name([&](Directory dir, const char* name) { names[i++] = {&row, dir, name}; });
        Name::sort(names.data, names.size);
        name_charge.commit();
    }
    row_charge.commit();
    return 0;
}

void activate(user::Process& p) {
    LockedIrq guard(lock);
    owner = p.incarnation;
    processed = 0;
}

void retire(user::Process& p) {
    {
        LockedIrq guard(lock);
        if (owner != p.incarnation)
            return;
        owner = 0;
        if (reload_pending)
            finish_reload(-TU_ECONNRESET);
    }
    // Leave the last complete generation in force. Removed hardware is always
    // checked against the live catalog even while the manager is restarting.
    completion.wake_all();
}

void driver_choice(uint64_t record, char (&choice)[64]) {
    choice[0] = 0;
    View view;
    if (const auto* image = view.get())
        if (const auto* row = image->find(pci_id(record)))
            __builtin_memcpy(choice, row->rule.driver, sizeof(choice));
}

long manage(user::Process& p, tunix_device_control& r) {
    switch (r.operation) {
    case TU_DEVM_LOOKUP: {
        if (!r.sequence || r.count || r.reload)
            return -TU_EINVAL;
        tunix_device_record record;
        if (!lookup(r.sequence, record))
            return -TU_ENODEV;
        return user::copy_to(*p.space, r.data, &record, sizeof(record)) ? 0 : -TU_EFAULT;
    }
    case TU_DEVM_FROM_FD:
        return r.sequence || r.count || r.reload ? -TU_EINVAL : from_fd(p, r.fd, r.data);
    case TU_DEVM_SETTINGS:
        return r.count || r.reload ? -TU_EINVAL : settings(p, r);
    case TU_DEVM_RELOAD:
    case TU_DEVM_SETTLE:
        if (r.sequence || r.count || r.data || r.reload)
            return -TU_EINVAL;
        if (r.operation == TU_DEVM_SETTLE)
            return settle();
        return user::may_administer_machine(p) ? reload() : -TU_EPERM;
    case TU_DEVM_SCAN:
    case TU_DEVM_APPLY:
    case TU_DEVM_FAILED:
        break;
    default:
        return -TU_EINVAL;
    }
    if (user::active_service_role(p) != service_image::Role::device_policy)
        return -TU_EPERM;
    {
        LockedIrq guard(lock);
        if (owner != p.incarnation)
            return -TU_EPERM;
        if (r.operation == TU_DEVM_FAILED) {
            if (r.sequence || r.count || r.data || !r.reload || r.reload != reload_pending)
                return -TU_EINVAL;
            finish_reload(-TU_EINVAL);
        }
    }
    if (r.operation == TU_DEVM_FAILED) {
        completion.wake_all();
        return 0;
    }
    if (r.operation == TU_DEVM_SCAN)
        return r.count || r.reload || r.data ? -TU_EINVAL : scan(r.sequence);
    return commit(p, r);
}
}
