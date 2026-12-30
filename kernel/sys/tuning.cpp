// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/tuning.hpp>
#include <kernel/block_device.hpp>
#include <kernel/pty.hpp>
#include <kernel/mount_namespace.hpp>
#include <kernel/storage_profile.hpp>
#include <kernel/pager.hpp>
#include <kernel/user_memory.hpp>
#include <kernel/clock.hpp>
#include <kernel/scratch.hpp>
#include <kernel/file_cache.hpp>
#include <kernel/wait.hpp>
#include <kernel/debug.hpp>
#include <kernel/memory.hpp>
#include <kernel/frame_cache.hpp>
#include <kernel/smp.hpp>
#include <kernel/vfs.hpp>
#include <kernel/inotify.hpp>
#include <kernel/ipc_queue_limits.hpp>
#include <kernel/network_socket.hpp>
#include <tunix/abi.h>

namespace kernel::tuning {
namespace {
struct Setting {
    const char* name;
    const char* unit;
    uint64_t minimum, maximum, initial, value;
    bool writable = true;
};

namespace mq = ipc::queue_limits;
namespace sysv_msg = ipc::sysv_message_limits;
namespace sem = ipc::sysv_semaphore_limits;
namespace shm = ipc::sysv_shared_limits;

// P9 qualified automatic short requests with the workload hierarchy.
constexpr uint64_t short_bursts_default = TUNIX_SCHED_WORKLOAD_GROUPS;

Setting settings[] = {
    {"vm.file_cache_pages", "pages", 0, cache::maximum_capacity, 0, 0},
    {"vm.readahead_pages", "pages", 0, 64, 64, 64},
    {"vm.writeback_pages", "pages", 1, 128, 128, 128},
    {"vm.dirty_percent", "percent", 25, 75, 50, 50},
    {"kern.sched.protect_ns", "ns", 0, 1000000000, TUNIX_SCHED_PROTECT_NS, TUNIX_SCHED_PROTECT_NS},
    {"vm.ext2_peak_publishers", "operations", 0, UINT32_MAX, 0, 0, false},
    {"fs.ext2.reclaim_blocks", "blocks", 1, 4096, 4096, 4096},
    {"fs.ext2.reservation_blocks", "blocks", 0, 4096 * 8, 64, 64},
    {"fs.ext4.reservation_kib", "KiB", 0, 4096 * 8 * 4, 8192, 8192},
    {"fs.ext4.max_batch_time", "us", 0, 1000000, 15000, 15000},
    {"fs.ext4.full_commits", "transactions", 0, UINT64_MAX, 0, 0, false},
    {"fs.ext4.fast_commits", "transactions", 0, UINT64_MAX, 0, 0, false},
    {"fs.ext4.log_bytes", "bytes", 0, UINT64_MAX, 0, 0, false},
    {"fs.ext4.checkpoints", "checkpoints", 0, UINT64_MAX, 0, 0, false},
    {"fs.ext4.aborts", "filesystems", 0, UINT64_MAX, 0, 0, false},
    {"vm.dirty_age_ms", "ms", 0, 60000, 100, 100},
    {"vm.read_inflight", "requests", 0, block::read_span_limit, 0, 0},
    {"vm.cache_max_pages", "pages", 0, cache::maximum_capacity, 0, 0},
    {"vm.cache_free_pages", "pages", 128, 65536, 4096, 4096},
    {"vm.cache_refaults", "pages", 0, UINT64_MAX, 0, 0, false},
    {"vm.cache_evictions", "pages", 0, UINT64_MAX, 0, 0, false},
    {"vm.cache_shard_hits", "hits", 0, UINT64_MAX, 0, 0, false},
    {"vm.cache_descriptors", "slots", 0, cache::maximum_capacity, 128, 128, false},
    {"vm.inode_cache_entries", "entries", 0, UINT32_MAX, 0, 0},
    {"vm.dentry_cache_entries", "entries", 0, UINT32_MAX, 0, 0},
    {"vm.metadata_reclaimed", "objects", 0, UINT64_MAX, 0, 0, false},
    {"vm.parallel_reads", "bool", 0, 1, 1, 1},
    {"vm.domain_profile", "bool", 0, 1, 0, 0},
    {"vm.domain_wait_ns", "ns", 0, UINT64_MAX, 0, 0, false},
    {"vm.domain_read_peak", "readers", 0, UINT32_MAX, 0, 0, false},
    {"vm.write_inflight", "requests", 0, block::read_span_limit, 0, 0},
    {"vm.dirty_background_percent", "percent", 1, 74, 25, 25},
    {"vm.dirty_device_pages", "pages", 0, cache::maximum_capacity, 0, 0},
    {"vm.dirty_pause_us", "us", 0, 10000, 100, 100},
    {"vm.storage_profile", "bank", 0, 8, 0, 0},
    {"vm.scratch_pages", "pages", 0, 16384, 2048, 2048},
    {"vm.scratch_hits", "borrows", 0, UINT64_MAX, 0, 0, false},
    {"vm.scratch_misses", "borrows", 0, UINT64_MAX, 0, 0, false},
    {"vm.scratch_backing", "pages", 0, 16384, 0, 0, false},
    {"vm.range_mapping", "bool", 0, 1, 1, 1},
    {"vm.page_batch_pages", "pages", 1, 64, 32, 32},
    // Linux mm/memory.c defaults to 64 KiB. A fault window never spans
    // more than one x86 leaf page table. One means demand only.
    {"vm.fault_around_pages", "pages", 1, 512, 16, 16},
    {"vm.page_mkwrite_pages", "pages", 1, cache::io_pages, 16, 16},
    {"vm.read_ahead_windows", "windows", 0, 4, 4, 4},
    {"vm.write_ahead_windows", "windows", 0, 2, 2, 2},
    {"vm.read_zero_full", "bool", 0, 1, 0, 0},
    {"vm.io_completion_pages", "pages", 1, 64, 32, 32},
    {"kern.fast_clock", "bool", 0, 1, 1, 1},
    {"vm.image_maps", "maps", 0, UINT64_MAX, 0, 0, false},
    {"vm.image_shared_faults", "pages", 0, UINT64_MAX, 0, 0, false},
    {"vm.image_private_faults", "pages", 0, UINT64_MAX, 0, 0, false},
    {"vm.image_cow_faults", "pages", 0, UINT64_MAX, 0, 0, false},
    {"vm.image_reclaim_ptes", "PTEs", 0, UINT64_MAX, 0, 0, false},
    {"vm.image_refaults", "PTEs", 0, UINT64_MAX, 0, 0, false},
    {"vm.image_second_chances", "PTEs", 0, UINT64_MAX, 0, 0, false},
    {"vm.image_reclaim_scans", "PTEs", 0, UINT64_MAX, 0, 0, false},
    {"vm.image_fault_retries", "faults", 0, UINT64_MAX, 0, 0, false},
    {"vm.image_reclaim", "bool", 0, 1, 1, 1},
    {"vm.image_reclaim_age", "bool", 0, 1, 1, 1},
    {"vm.reclaim_pages", "pages", 0, cache::maximum_capacity, 0, 0},
    {"vm.compress.pool_bytes", "bytes", 0, uint64_t(1) << 46, 0, 0},
    {"vm.compress.reclaim_pages", "pages", 0, 32768, 0, 0},
    {"vm.compress.pageouts", "pages", 0, UINT64_MAX, 0, 0, false},
    {"vm.compress.restores", "pages", 0, UINT64_MAX, 0, 0, false},
    {"vm.compress.pool_used", "bytes", 0, UINT64_MAX, 0, 0, false},
    {"vm.compress.enabled", "bool", 0, 1, 1, 1},
    {"vm.compress.workers", "workers", 1, 1, 1, 1},
    {"vm.compress.scan_pages", "pages", 16, 4096, 256, 256},
    {"vm.compress.age_ms", "ms", 1, 60000, 250, 250},
    {"vm.compress.min_saving", "bytes", 128, 3072, 512, 512},
    {"vm.compress.budget_us", "us", 100, 10000, 2000, 2000},
    {"vm.compress.reject_ms", "ms", 1, 60000, 5000, 5000},
    {"vm.compress.logical_bytes", "bytes", 0, UINT64_MAX, 0, 0, false},
    {"vm.compress.metadata_bytes", "bytes", 0, UINT64_MAX, 0, 0, false},
    {"vm.compress.encoded_bytes", "bytes", 0, UINT64_MAX, 0, 0, false},
    {"vm.compress.net_bytes", "bytes", 0, UINT64_MAX, 0, 0, false},
    {"vm.compress.capacity_rejects", "pages", 0, UINT64_MAX, 0, 0, false},
    {"vm.compress.savings_rejects", "pages", 0, UINT64_MAX, 0, 0, false},
    {"vm.compress.alloc_failures", "operations", 0, UINT64_MAX, 0, 0, false},
    {"vm.compress.scans", "pages", 0, UINT64_MAX, 0, 0, false},
    {"vm.compress.direct_attempts", "operations", 0, UINT64_MAX, 0, 0, false},
    {"vm.compress.direct_progress", "operations", 0, UINT64_MAX, 0, 0, false},
    {"vm.compress.worker_ns", "ns", 0, UINT64_MAX, 0, 0, false},
    {"vm.compress.reserve_pages", "pages", 0, UINT64_MAX, 0, 0, false},
    {"vm.compress.pageout_ns", "ns", 0, UINT64_MAX, 0, 0, false},
    {"vm.compress.restore_ns", "ns", 0, UINT64_MAX, 0, 0, false},
    {"vm.compress.restore_max_ns", "ns", 0, UINT64_MAX, 0, 0, false},
    {"vm.compress.waits", "operations", 0, UINT64_MAX, 0, 0, false},
    {"vm.compress.restore_failures", "operations", 0, UINT64_MAX, 0, 0, false},
    {"vm.compress.worker_cpu_ns", "ns", 0, UINT64_MAX, 0, 0, false},
    {"vm.physical_pages", "pages", 0, UINT64_MAX, 0, 0, false},
    {"vm.free_pages", "pages", 0, UINT64_MAX, 0, 0, false},
    {"kern.sched.request_ns", "ns", 250000, 20000000, 5000000, 5000000, bool(TUNIX_SCHED_EEVDF)},
    {"kern.sched.short_bursts", "bool", 0, 1, short_bursts_default, short_bursts_default,
     bool(TUNIX_SCHED_EEVDF)},
    {"kern.sched.input_wakeup", "bool", 0, 1, 0, 0, bool(TUNIX_SCHED_EEVDF)},
    {"kern.sched.idle_wake", "mode", 0, 2, 0, 0, bool(TUNIX_SCHED_EEVDF)},
    {"kern.sched.handoff_ns", "ns", 0, 20000, 5000, 5000, bool(TUNIX_SCHED_EEVDF)},
    {"kern.sched.smt", "mode", 0, 2, 1, 1, bool(TUNIX_SCHED_EEVDF&& TUNIX_SCHED_LLC_ASSIST)},
    {"kern.sched.smt_process", "bool", 0, 1, 1, 1,
     bool(TUNIX_SCHED_EEVDF && TUNIX_SCHED_LLC_ASSIST && TUNIX_SCHED_TOPOLOGY)},
    {"vm.cache_frames", "pages", 0, UINT32_MAX, 0, 0, false},
    {"vm.cache_dirty", "pages", 0, UINT32_MAX, 0, 0, false},
    {"vm.cache_reads", "requests", 0, UINT64_MAX, 0, 0, false},
    {"vm.cache_writes", "requests", 0, UINT64_MAX, 0, 0, false},
    {"fs.nr_open", "descriptors", 64, vfs::max_descriptors, vfs::max_descriptors,
     vfs::max_descriptors},
    {"fs.mqueue.queues_max", "queues", 0, INT32_MAX, mq::queues, mq::queues},
    {"fs.mqueue.msg_max", "messages", 1, mq::hard_messages, mq::messages, mq::messages},
    {"fs.mqueue.msgsize_max", "bytes", 128, mq::hard_payload, mq::payload, mq::payload},
    {"fs.mqueue.msg_default", "messages", 1, mq::hard_messages, mq::messages, mq::messages},
    {"fs.mqueue.msgsize_default", "bytes", 128, mq::hard_payload, mq::payload, mq::payload},
    {"kern.sysv.msgmni", "queues", 0, sysv_msg::queue_ceiling, sysv_msg::queues, sysv_msg::queues},
    {"kern.sysv.msgmax", "bytes", 0, INT32_MAX, sysv_msg::payload, sysv_msg::payload},
    {"kern.sysv.msgmnb", "bytes", 0, INT32_MAX, sysv_msg::queue_bytes, sysv_msg::queue_bytes},
    {"kern.sysv.semmni", "sets", 0, ipc::sysv_id_ceiling, sem::sets, sem::sets},
    {"kern.sysv.semmsl", "semaphores", 0, uint64_t(UINT16_MAX) + 1, sem::per_set, sem::per_set},
    {"kern.sysv.semmns", "semaphores", 0, INT32_MAX, sem::total, sem::total},
    {"kern.sysv.semopm", "operations", 0, INT32_MAX, sem::operations, sem::operations},
    {"kern.sysv.shmmni", "segments", 0, ipc::sysv_id_ceiling, shm::segments, shm::segments},
    {"kern.sysv.shmmax", "bytes", 0, UINT64_MAX, shm::size, shm::size},
    {"kern.sysv.shmall", "pages", 0, UINT64_MAX, shm::pages, shm::pages},
    {"fs.pipe-max-size", "bytes", 4096, uint64_t(1) << 30, 1 << 20, 1 << 20},
    {"fs.pipe-user-pages-soft", "pages", 0, UINT64_MAX, 16384, 16384},
    {"fs.pipe-user-pages-hard", "pages", 0, UINT64_MAX, 0, 0},
    {"net.core.somaxconn", "connections", 0, INT32_MAX, 4096, 4096},
    {"net.broker_rpc_pending", "requests", 0, UINT64_MAX, 0, 0, false},
    {"net.core.optmem_max", "bytes", 0, INT32_MAX, 128 * 1024, 128 * 1024},
    {"net.core.wmem_default", "bytes", 4608, INT32_MAX, 212992, 212992},
    {"net.core.wmem_max", "bytes", 0, INT32_MAX, 212992, 212992},
    {"net.core.rmem_default", "bytes", 2304, INT32_MAX, 212992, 212992},
    {"net.core.rmem_max", "bytes", 0, INT32_MAX, 212992, 212992},
    {"vm.wired_shm_system_limit", "pages", 0, UINT64_MAX, 0, 0},
    {"vm.wired_shm_uid_limit", "pages", 0, UINT64_MAX, 0, 0},
    {"vm.wired_shm_pages_used", "pages", 0, UINT64_MAX, 0, 0, false},
    {"vm.wired_shm_objects", "objects", 0, UINT64_MAX, 0, 0, false},
    {"vm.service_mapping_system_limit", "pages", 0, UINT64_MAX, 0, 0},
    {"vm.service_mapping_space_limit", "pages", 0, UINT64_MAX, 0, 0},
    {"vm.service_mapping_pages_used", "pages", 0, UINT64_MAX, 0, 0, false},
    {"kernel.pty.max", "pairs", 0, INT32_MAX, 4096, 4096},
    {"kernel.pty.nr", "pairs", 0, INT32_MAX, 0, 0, false},
    {"user.max_mnt_namespaces", "namespaces", 0, INT32_MAX, UINT64_MAX, UINT64_MAX},
    {"fs.mount-max", "mounts", 1, INT32_MAX, 100000, 100000},
    {"kern.sched.wake_defer_ns", "ns", 0, 50000, 0, 0, bool(TUNIX_SCHED_EEVDF)},
    {"fs.inotify.max_user_instances", "instances", 0, INT32_MAX, 128, 128},
    {"fs.inotify.max_user_watches", "watches", 0, INT32_MAX, 8192, 8192},
    {"fs.inotify.max_queued_events", "events", 0, INT32_MAX, 16384, 16384},
    {"fs.inotify.instances", "instances", 0, UINT64_MAX, 0, 0, false},
    {"fs.inotify.watches", "watches", 0, UINT64_MAX, 0, 0, false},
    {"fs.inotify.queue_bytes", "bytes", 0, UINT64_MAX, 0, 0, false},
    {"fs.inotify.overflows", "episodes", 0, UINT64_MAX, 0, 0, false},
    {"fs.inotify.coalesced", "events", 0, UINT64_MAX, 0, 0, false},
    {"vm.thp.enabled", "mode", 0, 2, 2, 2},
    {"vm.thp.pmd_fault", "bool", 0, 1, 1, 1},
    {"vm.thp.small_order", "order", 0, memory::PageAllocator::span_order - 1, 4, 4},
    {"vm.thp.background", "bool", 0, 1, 1, 1},
    {"vm.thp.defrag", "mode", 0, 4, 1, 1},
    {"vm.thp.shrink_underused", "bool", 0, 1, 1, 1},
    {"vm.cache_folio_order", "order", 0, __builtin_ctz(cache::io_pages),
     __builtin_ctz(cache::io_pages), __builtin_ctz(cache::io_pages)},
    {"vm.thp.file", "mode", 0, 2, 1, 1},
    {"vm.free_2m_spans", "extents", 0, UINT64_MAX, 0, 0, false},
    {"vm.tlb_shootdowns", "operations", 0, UINT64_MAX, 0, 0, false},
    {"vm.tlb_targets", "IPIs", 0, UINT64_MAX, 0, 0, false},
#define VM_COUNTER(id, name, unit) {"vm." name, unit, 0, UINT64_MAX, 0, 0, false},
#include <kernel/vm_counters.inc>
#undef VM_COUNTER
};
static_assert(sizeof(settings) / sizeof(settings[0]) == count);
unsigned ext2_publishers = 0;
thread::Mutex gate;
uint64_t generation = 1;

bool equal(const char* a, const char* b) {
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}

void text(char* destination, const char* source) {
    while ((*destination++ = *source++)) {
    }
}
}

uint64_t get(Key key) {
    if (key == free_spans)
        return memory::pages.free_spans();
    if (key == tlb_shootdowns)
        return smp::shootdown_count();
    if (key == tlb_targets)
        return smp::shootdown_targets();
    if (key >= vm_frame_requests && key - vm_frame_requests < unsigned(memory::Counter::count))
        return memory::total(memory::Counter(key - vm_frame_requests));
    if (key == physical_pages)
        return memory::pages.managed_pages();
    if (key == free_pages)
        return memory::pages.free_pages();
    if (key == network_broker_rpc_pending)
        return network_socket::pending_requests();
    if (key == wired_shm_pages_used || key == wired_shm_objects)
        return user::wired_shared_usage(key == wired_shm_objects);
    if (key == service_mapping_pages_used)
        return user::service_mapping_pages();
    if (key == pty_pairs)
        return terminal::pty::retained_pairs();
    if (key == compression_pool_bytes)
        return vm::compressed::limit();
    if (key == compression_pool_used)
        return vm::compressed::stats().charged_bytes;
    if (key == compression_pageouts)
        return vm::pager::stats().pageouts;
    if (key == compression_restores)
        return vm::pager::stats().restores;
    if (key >= compression_logical_bytes && key <= compression_worker_cpu_ns) {
        const auto pool = vm::compressed::stats();
        const auto pager = vm::pager::stats();
        const auto logical = pool.entries * 4096;
        const uint64_t values[] = {logical,
                                   pool.metadata_bytes,
                                   pool.encoded_bytes,
                                   logical > pool.charged_bytes ? logical - pool.charged_bytes : 0,
                                   pool.rejected_capacity,
                                   pool.rejected_savings,
                                   pool.allocation_failures,
                                   pager.scans,
                                   pager.direct_attempts,
                                   pager.direct_progress,
                                   pager.worker_ns,
                                   pager.reserve_pages,
                                   pager.pageout_ns,
                                   pager.restore_ns,
                                   pager.restore_max_ns,
                                   pager.waits,
                                   pager.failures,
                                   pager.worker_cpu_ns};
        static_assert(sizeof(values) / sizeof(values[0]) ==
                      compression_worker_cpu_ns - compression_logical_bytes + 1);
        return values[key - compression_logical_bytes];
    }
    if (key >= image_maps && key <= image_fault_retries)
        return user::image_metric(key - image_maps);
    if (key >= scratch_hits && key <= scratch_backing)
        return memory::scratch_metric(key - scratch_hits);
    if (key >= cache_frames && key <= cache_writes)
        return cache::metric(4 + key - cache_frames);
    if (key >= cache_refaults && key <= cache_descriptors)
        return cache::metric(key - cache_refaults);
    const auto value = __atomic_load_n(&settings[key].value, __ATOMIC_ACQUIRE);
    if (key == mount_namespace_uid_max && value == UINT64_MAX)
        return vfs::mount_namespace_uid_default();
    return value;
}

void memory_defaults(uint64_t bytes, unsigned cpu_count) {
    if (!gate.lock())
        debug::panic("pager", "default publication failed");
    settings[compression_pool_bytes].initial = settings[compression_pool_bytes].value = bytes;
    settings[compression_workers].maximum = cpu_count;

    // I/O buffers follow outstanding operations, including sleeping callers
    // and device queues. A per-CPU limit caused mapping churn with several
    // streams per CPU. Retain up to 1/64 of managed RAM on demand. Pressure
    // can reclaim any idle loan. Excess active borrowers still allocate.
    auto& scratch = settings[scratch_pages];
    scratch.maximum = settings[scratch_backing].maximum = memory::pages.managed_pages();
    scratch.initial = scratch.value = scratch.maximum / 64;
    auto& watches = settings[inotify_max_watches];
    watches.initial = watches.value =
        vfs::inotify::watch_default(memory::pages.managed_pages() * memory::page_size);
    vm::compressed::configure(bytes);
    ++generation;
    gate.unlock();
}

void notification_metric(Key key, int delta) {
    if (key < inotify_instances || key > inotify_coalesced)
        debug::panic("inotify", "invalid metric");
    __atomic_add_fetch(&settings[key].value, delta, __ATOMIC_RELAXED);
}

void domain_wait(uint64_t ns) {
    __atomic_add_fetch(&settings[domain_wait_ns].value, ns, __ATOMIC_RELAXED);
}

void domain_reader(unsigned active) {
    auto& peak = settings[domain_read_peak].value;
    auto old = __atomic_load_n(&peak, __ATOMIC_RELAXED);
    while (old < active && !__atomic_compare_exchange_n(&peak, &old, uint64_t(active), false,
                                                        __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
    }
}

// Counts are observational, never a durability or progress predicate.
// Keep accounting off the hot per-block path.
void ext4_commit(bool fast, uint64_t bytes) {
    auto& count = settings[fast ? ext4_fast_commits : ext4_full_commits].value;
    __atomic_add_fetch(&count, uint64_t(1), __ATOMIC_RELAXED);
    __atomic_add_fetch(&settings[ext4_log_bytes].value, bytes, __ATOMIC_RELAXED);
}

void ext4_checkpoint() {
    __atomic_add_fetch(&settings[ext4_checkpoints].value, uint64_t(1), __ATOMIC_RELAXED);
}

void ext4_abort() {
    __atomic_add_fetch(&settings[ext4_aborts].value, uint64_t(1), __ATOMIC_RELAXED);
}

void reclaimed_metadata() {
    __atomic_add_fetch(&settings[metadata_reclaimed].value, uint64_t(1), __ATOMIC_RELAXED);
}

void ext2_publication(bool begin) {
    if (!begin) {
        if (!__atomic_fetch_sub(&ext2_publishers, 1u, __ATOMIC_ACQ_REL))
            debug::panic("ext2", "publication observation underflow");
        return;
    }
    const auto active = __atomic_add_fetch(&ext2_publishers, 1u, __ATOMIC_ACQ_REL);
    auto& peak = settings[ext2_peak_publishers].value;
    auto old = __atomic_load_n(&peak, __ATOMIC_RELAXED);
    while (old < active && !__atomic_compare_exchange_n(&peak, &old, uint64_t(active), false,
                                                        __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
    }
}

long control(tunix_sysctl_request& request) {
    if (request.version != TUNIX_SYSCTL_VERSION || request.bytes != sizeof(request) ||
        request.reserved[0] || request.reserved[1] || request.flags ||
        request.operation < TU_SYSCTL_READ || request.operation > TU_SYSCTL_NEXT)
        return -TU_EINVAL;
    bool terminated = false;
    for (auto c : request.name)
        if (!c) {
            terminated = true;
            break;
        }
    if (!terminated)
        return -TU_EINVAL;
    unsigned index = count;
    if (request.operation == TU_SYSCTL_NEXT) {
        if (request.cursor >= count)
            return -TU_ENOENT;
        index = unsigned(request.cursor);
    } else {
        if (request.cursor)
            return -TU_EINVAL;
        for (unsigned i = 0; i < count; ++i)
            if (equal(request.name, settings[i].name)) {
                index = i;
                break;
            }
    }
    if (index == count)
        return -TU_ENOENT;
    if (!gate.lock())
        return -TU_EINTR;

    struct Unlock {
        bool held = true;

        void release() {
            if (held)
                gate.unlock();
            held = false;
        }

        ~Unlock() {
            release();
        }
    } unlock;

    auto& setting = settings[index];
    const auto operation = request.operation;
    if (operation == TU_SYSCTL_WRITE) {
        if (!setting.writable)
            return -TU_EPERM;
        if (request.generation && request.generation != generation)
            return -TU_EAGAIN;
        if (request.value < setting.minimum || request.value > setting.maximum)
            return -TU_ERANGE;
        if (request.value && ((index == file_pages && request.value < 32) ||
                              ((index == cache_max_pages || index == dirty_device_pages) &&
                               request.value < cache::capacity)))
            return -TU_ERANGE;
        if (generation == UINT64_MAX)
            return -TU_EOVERFLOW;
        if (index == storage_profile && request.value && !kernel::storage_profile::prepare())
            return -TU_ENOMEM;
        if (index == pipe_max_size && (request.value & (request.value - 1)))
            request.value = uint64_t(1) << (64 - __builtin_clzll(request.value));
        __atomic_store_n(&setting.value, request.value, __ATOMIC_RELEASE);
        if (index == fast_clock)
            clock::configure_userspace(request.value != 0);
        if (index == compression_pool_bytes)
            vm::compressed::configure(request.value);
        ++generation;
    }
    request = {};
    request.version = TUNIX_SYSCTL_VERSION;
    request.bytes = sizeof(request);
    request.operation = operation;
    request.flags = TU_SYSCTL_GLOBAL | (setting.writable ? TU_SYSCTL_WRITABLE : 0);
    request.cursor = operation == TU_SYSCTL_NEXT ? index + 1 : 0;
    request.generation = generation;
    request.value = get(Key(index));
    request.minimum = setting.minimum;
    request.maximum = setting.maximum;
    request.initial =
        index == mount_namespace_uid_max ? vfs::mount_namespace_uid_default() : setting.initial;
    text(request.name, setting.name);
    text(request.unit, setting.unit);
    if (operation == TU_SYSCTL_WRITE &&
        (index == reclaim_pages || index == compression_reclaim_pages)) {
        const auto maximum = size_t(request.value);
        // Publication/readback describes admission, not promised progress.
        // Cache/backend work must not block unrelated control/statistic reads.
        unlock.release();
        if (index == compression_reclaim_pages)
            (void)vm::pager::reclaim(unsigned(maximum), false);
        else
            (void)cache::reclaim(maximum, false);
    }
    return 0;
}
}
