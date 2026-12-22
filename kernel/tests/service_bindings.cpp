// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/service_bindings.hpp>
#if TUNIX_SELF_TESTS
#include <kernel/heap.hpp>
#include <kernel/frame_cache.hpp>
#include <kernel/debug.hpp>
#include <kernel/console.hpp>
#include "../proc/user_internal.hpp"
#include <new>

namespace kernel::service_binding {
namespace {
enum class Failure { none, backing, owner, attach, copyout, activate, detach };

struct Fixture {
    user::Space* server;
    unsigned attached = 0, detached = 0, exported = 0;
    bool owner = true, attach = true, publish = true, activate = true, confirm = true;
}* fixture;

const vfs::Operations operations{};
const Backend backend{0,
                      [] {},
                      [] {},
                      [](const vfs::File& file) { return file.operations == &operations; },
                      [](user::Process&, vfs::File&) { return true; },
                      [](vfs::File&, uint64_t& incarnation) -> user::Space* {
                          if (!fixture->owner)
                              return nullptr;
                          incarnation = 1;
                          user::retain_space(*fixture->server);
                          return fixture->server;
                      },
                      [](vfs::File&, uint64_t, uint64_t, const uintptr_t (&)[3]) -> long {
                          ++fixture->attached;
                          return fixture->attach ? 0 : -TU_EIO;
                      },
                      [](vfs::File&, uint64_t, uint64_t) {
                          ++fixture->detached;
                          return fixture->confirm;
                      },
                      [](uint64_t, uint32_t* open) {
                          if (!fixture->activate)
                              return false;
                          __atomic_store_n(open, 1u, __ATOMIC_RELEASE);
                          return true;
                      },
                      [] {}};

long publish(user::Process&, uintptr_t, uint32_t, unsigned, uint64_t, uintptr_t) {
    ++fixture->exported;
    return fixture->publish ? 0 : -TU_EFAULT;
}

void check(bool okay) {
    if (!okay)
        debug::panic("service-binding-test", "rollback/accounting invariant");
}
}

void Pool::self_test() {
    // Real pool, VM metadata, page tables, inert backing and FD pins. Only the
    // peer callbacks/copyout are synthetic. No userspace task exists yet, so the
    // VM's existing bootstrap failpoints cannot affect another process.
    memory::trim_heap();
    memory::drain_frame_caches();
    const auto baseline = memory::pages.free_pages();
    unsigned runs = 0;
    bool grouped = false;
    auto run = [&](size_t frames, size_t metadata, Failure failure) {
        auto* storage = memory::allocate(sizeof(user::Process), alignof(user::Process));
        check(storage);
        auto* process = new (storage) user::Process;
        process->space = user::create_space();
        process->files = vfs::create_files();
        Fixture state{user::create_space()};
        fixture = &state;
        check(process->space && process->files && state.server);
        auto* file_storage = memory::allocate(sizeof(vfs::File), alignof(vfs::File));
        check(file_storage);
        auto* file = new (file_storage) vfs::File;
        file->operations = &operations;
        file->flags = TU_O_RDWR;
        const auto fd = vfs::install_reference(*process->files, *file, false);
        check(fd >= 0);
        auto policy = backend;
        if (grouped)
            policy.group_lane = [](const vfs::File&, unsigned& lane) -> unsigned {
                lane = 129;
                return 256;
            };
        Pool pool(policy);
        pool.test_no_backing_ = failure == Failure::backing;
        state.owner = failure != Failure::owner;
        state.attach = failure != Failure::attach;
        state.publish = failure != Failure::copyout;
        state.activate = failure != Failure::activate;
        state.confirm = failure != Failure::detach;
        user::test_vm_allocations(frames, metadata);
        const auto result = pool.enroll(*process, fd, 0, publish);
        user::test_vm_allocations(SIZE_MAX, SIZE_MAX);

        // A clean rollback alone is insufficient: each injected peer failure
        // must reach its intended publication boundary and return its error.
        if (failure == Failure::none) {
            check(result == 0 || result == -TU_ENOMEM);
            check(state.attached == unsigned(!result) && state.exported == unsigned(!result));
        } else {
            const auto expected = failure == Failure::backing || failure == Failure::owner
                                      ? -TU_ENOMEM
                                  : failure == Failure::copyout ? -TU_EFAULT
                                  : failure == Failure::detach  ? 0
                                                                : -TU_EIO;
            check(result == expected);
            check(state.attached == unsigned(failure >= Failure::attach) &&
                  state.exported == unsigned(failure >= Failure::copyout));
        }
        if (!result) {
            check(failure == Failure::none || failure == Failure::detach);
            check(process->files->service_bindings == 1);
            check(process->space->live_service_mappings == 3 &&
                  state.server->live_service_mappings == 3);
            // Retirement must use prepaid storage, including uncertain detach.
            user::test_vm_allocations(0, 0);
            const auto identity = binding(pool.identities_.lower_bound(0))->identity;
            check(pool.release(*process, UINT64_MAX) == -TU_ENOENT);
            check(pool.release(*process, identity) == 0);
            check(pool.release(*process, identity) == -TU_ENOENT);
            pool.retire_process(*process);
            user::test_vm_allocations(SIZE_MAX, SIZE_MAX);
        }
        check(!process->files->service_bindings && process->files->references == 1 &&
              process->space->references == 1 && state.server->references == 1 &&
              file->references == 2 && !process->space->live_service_mappings &&
              !state.server->live_service_mappings && state.attached == state.detached);
        const unsigned client_regions = state.exported ? 3 : 0;
        const unsigned server_regions = state.attached && !state.confirm ? 3 : 0;
        const size_t retained_bytes = (grouped ? control_pages + 2 : 3) * size_t(4096);
        check(process->space->service_reservations == client_regions &&
              process->space->service_bytes == (client_regions ? retained_bytes : 0) &&
              process->space->regions.count() == client_regions &&
              state.server->service_reservations == server_regions &&
              state.server->service_bytes == (server_regions ? retained_bytes : 0) &&
              state.server->regions.count() == server_regions);
        check(!pool.identities_.count() && !pool.descriptors_.count() &&
              !pool.by_provider_.count() && !pool.admitting_groups_.count());
        vfs::put(file);
        vfs::release(process->files);
        user::release_space(*process->space);
        user::release_space(*state.server);
        process->~Process();
        memory::deallocate(process);
        fixture = nullptr;
        ++runs;
        return result == 0;
    };
    for (unsigned mode = 0; mode < 2; ++mode) {
        grouped = mode != 0;
        for (unsigned kind = 0; kind < 2; ++kind) {
            bool succeeded = false;
            for (size_t budget = 0; budget < 128; ++budget)
                if (run(kind == 0 ? budget : SIZE_MAX, kind == 1 ? budget : SIZE_MAX,
                        Failure::none)) {
                    succeeded = true;
                    break;
                }
            check(succeeded);
        }
        constexpr Failure failures[]{Failure::backing, Failure::owner,    Failure::attach,
                                     Failure::copyout, Failure::activate, Failure::detach};
        for (const auto failure : failures)
            run(SIZE_MAX, SIZE_MAX, failure);
    }
    memory::trim_heap();
    memory::drain_frame_caches();
    check(memory::pages.free_pages() == baseline);
    console::printf("userspace: service binding allocation/rollback matrix passed cases=%u\n",
                    uint64_t(runs));
}
}
#endif
