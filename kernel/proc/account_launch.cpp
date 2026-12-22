// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "account_launch.hpp"
#include <kernel/cap_profile.hpp>
#include <kernel/clock.hpp>
#include <kernel/ipc.hpp>
#include <kernel/usb/seat.hpp>
#include <kernel/vfs_nodes.hpp>
#include <kernel/vfs_namespace.hpp>
#include <tunix/user_service.h>
#include <tunix/system_settings.h>
#include <new>

extern "C" const uint8_t tunix_login_start[], tunix_login_end[];

namespace kernel::user {
namespace {
// Approval is published while user-srv serializes account edits. A single
// generation change retires every still-pending decision without a process walk.
uint64_t epoch_counter = 1, next_serial = 0;
constexpr uint64_t approval_ns = 30000000000ull;

// Settings clients may have GUI worker threads. They never receive a new
// image or credentials, and still need a private process and login context.
bool ordinary(Process& p, bool launching = true) {
    if (!p.space || __atomic_load_n(&p.dying, __ATOMIC_ACQUIRE) ||
        (launching && __atomic_load_n(&p.task_count, __ATOMIC_ACQUIRE) != 1) ||
        __atomic_load_n(&p.space->process_owners, __ATOMIC_ACQUIRE) != 1 ||
        p.space->cap_generation || active_service_role(p) != service_image::Role::none ||
        !cap_profile::boot_view(p))
        return false;
    LockedIrq guard(p.authority_lock);
    const auto& u = p.credentials.user;
    const auto& g = p.credentials.group;
    return p.login.identity && !p.capability_mode && !p.no_new_privileges &&
           u.real == u.effective && u.saved == u.real && g.real == g.effective && g.saved == g.real;
}

// Called with the image gate held. A desktop app may have left the original
// terminal session, so use the immutable login and the active seat instead of
// granting it an exception to the terminal foreground check for sudo.
uint64_t desktop(Process& p, const tunix_desktop_review* expected = nullptr) {
    if (!ordinary(p, false))
        return 0;
    uint64_t login;
    uint32_t uid;
    {
        LockedIrq guard(p.authority_lock);
        login = p.login.identity;
        uid = p.login.uid;
        if (p.credentials.user.effective != uid ||
            (expected && (expected->login != login || expected->uid != uid ||
                          expected->image != p.image_epoch)))
            return 0;
    }
    return usb::seat::desktop_epoch(login, uid);
}

long review_desktop(Process& issuer, uintptr_t address) {
    if (active_service_role(issuer) != service_image::Role::users ||
        ipc::account_incarnation() != issuer.incarnation)
        return -TU_EPERM;
    tunix_desktop_review peer{};
    if (!copy_from(*issuer.space, &peer, address, sizeof(peer)))
        return -TU_EFAULT;
    if (peer.pid <= 0 || !peer.process || !peer.image || !peer.login)
        return -TU_EINVAL;
    auto* p = lookup(peer.pid);
    if (!p)
        return -TU_ESRCH;
    uint64_t current = 0;
    if (p->incarnation == peer.process && p->image_lock.try_lock()) {
        current = desktop(*p, &peer);
        p->image_lock.unlock();
    }
    put(*p);
    if (!current || (peer.seat && peer.seat != current))
        return -TU_ESTALE;
    peer.seat = current;
    return copy_to(*issuer.space, address, &peer, sizeof(peer)) ? 0 : -TU_EFAULT;
}

bool review(Process& p, tunix_account_review& out) {
    if (!ordinary(p) || !account_foreground(p, out))
        return false;
    out.version = TUNIX_ACCOUNT_EXEC_VERSION;
    out.size = sizeof(out);
    out.process = p.incarnation;
    out.pid = p.pid;
    out.image = p.image_epoch;
    out.uid = credentials(p).user.effective;
    out.login = p.login.identity;
    return true;
}

bool same(const tunix_account_review& a, const tunix_account_review& b) {
    return a.process == b.process && a.image == b.image && a.uid == b.uid && a.login == b.login &&
           a.session == b.session && a.foreground == b.foreground && a.terminal == b.terminal;
}

void destroy(AccountLaunch* request) {
    if (request) {
        request->~AccountLaunch();
        memory::deallocate(request);
    }
}

bool equal(const char* a, const char* b, size_t size) {
    for (size_t i = 0; i < size; ++i)
        if (a[i] != b[i])
            return false;
    return true;
}

bool hints(const Arguments& args) {
    const char* at = args.data;
    for (unsigned i = 0; i < args.argc; ++i)
        at += string_bytes(at);
    unsigned seen = 0;
    const char* allowed[] = {"TERM=", "COLORTERM=", "LANG="};
    for (unsigned i = 0; i < args.envc; ++i) {
        unsigned bit = 1;
        bool found = false;
        for (auto* key : allowed) {
            const auto length = string_bytes(key) - 1;
            if (!(seen & bit) && string_bytes(at) > length && equal(key, at, length)) {
                seen |= bit;
                at += length;
                found = true;
                break;
            }
            bit <<= 1;
        }
        if (!found || !*at)
            return false;
        while (*at) {
            const char c = *at++;
            if (!(c >= 'A' && c <= 'Z') && !(c >= 'a' && c <= 'z') && !(c >= '0' && c <= '9') &&
                c != '.' && c != '-' && c != '_')
                return false;
        }
        ++at;
    }
    return true;
}

long prepare(Process& p, AccountLaunch& plan, uintptr_t address) {
    tunix_account_request in{};
    if (!copy_from(*p.space, &in, address, sizeof(in)))
        return -TU_EFAULT;
    if (in.version != TUNIX_ACCOUNT_EXEC_VERSION || in.size != sizeof(in) ||
        (in.purpose != TU_USER_SU && in.purpose != TU_USER_SUDO) ||
        in.flags & ~(TU_ACCOUNT_SHELL | TU_ACCOUNT_LOGIN | TU_ACCOUNT_PTY) ||
        ((in.purpose == TU_USER_SU || (in.flags & TU_ACCOUNT_LOGIN)) &&
         !(in.flags & TU_ACCOUNT_SHELL)) ||
        !in.name[0] || in.name[sizeof(in.name) - 1] || in.storage < -1)
        return -TU_EINVAL;
    // Names are also copied into the provider review and the clean environment.
    // Keep just one spelling of a target in the request.
    for (size_t i = string_bytes(in.name); i < sizeof(in.name); ++i)
        if (in.name[i])
            return -TU_EINVAL;
    for (auto byte : in.reserved)
        if (byte)
            return -TU_EINVAL;
    if (!review(p, plan.peer))
        return -TU_EPERM;
    plan.provider = ipc::account_incarnation();
    if (!plan.provider)
        return -TU_ECONNREFUSED;
    plan.peer.purpose = in.purpose;
    plan.peer.flags = in.flags;
    __builtin_memcpy(plan.peer.name, in.name, sizeof(in.name));
    plan.storage = in.storage;
    Arguments path(TU_PATH_MAX + sizeof(uintptr_t));
    if (auto error = path.append_user(*p.space, in.path))
        return error;
    if (!*path.data)
        return -TU_ENOENT;
    if (path.used > sizeof(plan.path))
        return -TU_ENAMETOOLONG;
    __builtin_memcpy(plan.path, path.data, path.used);
    if (auto error = arguments(*p.space, in.argv, in.environment, plan.args))
        return error;
    if (!*plan.args.data || !hints(plan.args))
        return -TU_EINVAL;
    const size_t bytes =
        sizeof(plan) + (plan.args.data == plan.args.local ? 0 : plan.args.capacity);
    if (task_resource::reserve(plan.charge, task_resource::Kind::metadata,
                               task_resource::Origin::user, bytes) != task_resource::Error::none)
        return -TU_ENOMEM;

    // Pin the chosen file before authentication. A changed path, changed
    // standard slot or a new foreground job must start a new transaction.
    plan.cwd = current_directory(p);
    const auto authority = credentials(p);
    if (auto error = vfs::resolve(plan.cwd, plan.path, plan.entry, &authority, false, true,
                                  p.filesystem->mounts))
        return error;
    if (auto error = vfs::executable_image(plan.entry, plan.image, &authority))
        return error;
    if (plan.image.metadata().nosuid || (plan.image.metadata().mode & 06000))
        return -TU_EPERM;
    tunix_stat program{};
    vfs::stat(*plan.entry, program);
    plan.peer.device = program.st_dev;
    plan.peer.inode = program.st_ino;
    for (int i = 0; i < 3; ++i) {
        auto& slot = plan.stdio[i];
        const bool relay = !i && (in.flags & TU_ACCOUNT_PTY);
        const auto error = vfs::pin_description(*p.files, i, 0, slot);
        if (!(in.flags & TU_ACCOUNT_PTY) && (error == -TU_EBADF || (!error && slot.close_on_exec)))
            continue;
        if (error)
            return error;
        if (slot.close_on_exec ||
            ((in.flags & TU_ACCOUNT_PTY) && i && !vfs::terminal_file(*slot.file)) ||
            (!ipc::account_transport(*slot.file, relay) &&
             (relay || !vfs::account_stdio(*slot.file))))
            return -TU_EPERM;
    }
    auto serial = __atomic_load_n(&next_serial, __ATOMIC_RELAXED);
    do {
        if (serial == INT64_MAX)
            return -TU_EOVERFLOW;
    } while (!__atomic_compare_exchange_n(&next_serial, &serial, serial + 1, false,
                                          __ATOMIC_RELAXED, __ATOMIC_RELAXED));
    plan.peer.serial = serial + 1;
    return 0;
}

long provider(Process& issuer, uint64_t operation, uintptr_t address) {
    if (active_service_role(issuer) != service_image::Role::users ||
        ipc::account_incarnation() != issuer.incarnation)
        return -TU_EPERM;
    if (operation == TU_LOGIN_REVOKE) {
        if (address)
            return -TU_EINVAL;
        if (!__atomic_add_fetch(&epoch_counter, uint64_t(1), __ATOMIC_ACQ_REL))
            debug::panic("account", "authorization epoch exhausted");
        return 0;
    }
    tunix_account_approval grant{};
    auto& requested = grant.review;
    const bool issue = operation == TU_LOGIN_APPROVE;
    if (!copy_from(*issuer.space, &grant, address, issue ? sizeof(grant) : sizeof(requested)))
        return -TU_EFAULT;
    if (requested.version != TUNIX_ACCOUNT_EXEC_VERSION || requested.size != sizeof(requested) ||
        requested.pid <= 0 || !requested.process || !requested.image)
        return -TU_EINVAL;
    security::Credentials target;
    if (issue) {
        if (!requested.serial || grant.uid == UINT32_MAX || grant.gid == UINT32_MAX ||
            grant.reserved || grant.home[0] != '/' || grant.shell[0] != '/' ||
            grant.home[sizeof(grant.home) - 1] || grant.shell[sizeof(grant.shell) - 1])
            return -TU_EINVAL;
        target.user = {grant.uid, grant.uid, grant.uid};
        target.group = {grant.gid, grant.gid, grant.gid};
        if (auto error =
                prepare_supplementary_groups(issuer, grant.group_count, grant.groups, target))
            return error;
    }

    // Do not wait behind a client exec while the server holds the writer gate.
    // Even copyout is outside the client's gate.
    auto* p = lookup(requested.pid);
    if (!p)
        return -TU_ESRCH;
    tunix_account_review live{};
    long result = -TU_ESTALE;
    if (p->incarnation == requested.process && p->image_lock.try_lock()) {
        auto* plan = p->account_launch;
        if (p->image_epoch == requested.image && review(*p, live)) {
            if (!requested.serial)
                result = 0;
            else if (plan && !plan->until && plan->provider == issuer.incarnation &&
                     requested.serial == plan->peer.serial && same(live, plan->peer)) {
                live = plan->peer;
                if (!issue) {
                    result = 0;
                } else if (same(requested, live) && requested.flags == live.flags &&
                           requested.purpose == live.purpose && requested.device == live.device &&
                           requested.inode == live.inode &&
                           equal(requested.name, live.name, sizeof(live.name)) &&
                           (!(live.flags & TU_ACCOUNT_SHELL) ||
                            (string_bytes(plan->path) == string_bytes(grant.shell) &&
                             equal(plan->path, grant.shell, string_bytes(grant.shell))))) {
                    plan->target = target;
                    __builtin_memcpy(plan->home, grant.home, sizeof(plan->home));
                    __builtin_memcpy(plan->shell, grant.shell, sizeof(plan->shell));
                    plan->epoch = __atomic_load_n(&epoch_counter, __ATOMIC_ACQUIRE);
                    plan->until = clock::now() + approval_ns;
                    result = 0;
                }
            }
        }
        p->image_lock.unlock();
    }
    put(*p);
    if (!result && !issue && !copy_to(*issuer.space, address, &live, sizeof(live)))
        return -TU_EFAULT;
    return result;
}
}

long account_control(x86::InterruptFrame& frame, uint64_t operation, uintptr_t address) {
    auto& p = *current_task()->process;
    if (operation == TU_LOGIN_DESKTOP_REVIEW)
        return review_desktop(p, address);
    if (operation == TU_LOGIN_REVIEW || operation == TU_LOGIN_APPROVE ||
        operation == TU_LOGIN_REVOKE)
        return provider(p, operation, address);
    if (operation == TU_LOGIN_EXEC)
        return address ? -TU_EINVAL : execute_image(frame, 0, 0, 0, ExecSource::account);
    if (operation != TU_LOGIN_PREPARE && operation != TU_LOGIN_USERS &&
        operation != TU_LOGIN_DESKTOP_USERS && operation != TU_LOGIN_DISCARD)
        return -TU_EINVAL;
    if (!p.image_lock.try_lock())
        return -TU_EBUSY;

    struct Unlock {
        Process& p;

        ~Unlock() {
            p.image_lock.unlock();
        }
    } unlock{p};

    if (operation == TU_LOGIN_DISCARD) {
        if (address)
            return -TU_EINVAL;
        discard_launch(p);
        return 0;
    }
    if (operation == TU_LOGIN_USERS || operation == TU_LOGIN_DESKTOP_USERS) {
        // SSH sessions may not inherit init's discovery directory. Supply
        // connect-only discovery, never the monitor's privileged conversation.
        tunix_account_review peer{};
        if (address)
            return -TU_EINVAL;
        if (__atomic_load_n(&p.files->process_owners, __ATOMIC_ACQUIRE) != 1 ||
            (operation == TU_LOGIN_USERS ? !review(p, peer) : !desktop(p)))
            return -TU_EPERM;
        return ipc::install_account_directory(*p.files, true);
    }
    discard_launch(p);
    if (auto error = require_context_owner(p))
        return error;
    if (__atomic_load_n(&p.files->process_owners, __ATOMIC_ACQUIRE) != 1)
        return -TU_EBUSY;
    auto* memory = memory::allocate(sizeof(AccountLaunch), alignof(AccountLaunch));
    if (!memory)
        return -TU_ENOMEM;
    auto* plan = new (memory) AccountLaunch(tunix_exec_arguments_limit(main_stack_limit(*p.space)));
    if (auto error = prepare(p, *plan, address)) {
        destroy(plan);
        return error;
    }
    p.account_launch = plan;
    return long(plan->peer.serial);
}

AccountLaunch::~AccountLaunch() {
    for (auto& slot : stdio)
        vfs::put(slot.file);
    if (files)
        vfs::release(files);
}

void discard_launch(Process& p) {
    auto* old = p.account_launch;
    p.account_launch = nullptr;
    destroy(old);
}

LaunchAttempt::LaunchAttempt(Process& p, bool consume) {
    if (consume) {
        launch = p.account_launch;
        p.account_launch = nullptr;
    }
}

LaunchAttempt::~LaunchAttempt() {
    destroy(launch);
}

bool AccountLaunch::current(Process& p) const {
    tunix_account_review live{};
    return until && clock::now() < until && review(p, live) && same(live, peer) &&
           __atomic_load_n(&p.files->process_owners, __ATOMIC_ACQUIRE) == 1 &&
           ipc::account_incarnation() == provider &&
           __atomic_load_n(&epoch_counter, __ATOMIC_ACQUIRE) == epoch;
}

namespace {
// Decimal descriptor text, including a trailing NUL.
const char* descriptor_text(char (&text)[16], unsigned value) {
    auto* at = text + sizeof(text);
    *--at = 0;
    do {
        *--at = char('0' + value % 10);
        value /= 10;
    } while (value);
    return at;
}
}

long AccountLaunch::prepare_exec(Process& p) {
    if (!current(p) || !cwd.same_location(current_directory(p)))
        return -TU_ESTALE;
    vfs::Path checked;
    if (auto error = vfs::resolve(cwd, path, checked, &target, false, true, p.filesystem->mounts))
        return error;
    if (checked.view() != entry.view() || checked->node != entry->node)
        return -TU_ESTALE;
    if (!vfs::permitted(*entry->node, target, 1) ||
        (vfs::mount_restrictions(checked) & (vfs::mount_noexec | vfs::mount_nosuid)))
        return -TU_EACCES;
    if (peer.flags & TU_ACCOUNT_LOGIN) {
        if (auto error = vfs::resolve(p.filesystem->root, home, cwd, &target, false, true,
                                      p.filesystem->mounts))
            return error;
        if (!vfs::directory(*cwd) || !vfs::permitted(*cwd->node, target, 1))
            return -TU_EACCES;
    } else if (!vfs::permitted(*cwd->node, target, 1)) {
        // An inaccessible caller cwd (commonly /root) is not a usable working
        // directory for the target user.
        cwd = p.filesystem->root;
    }

    // Construct a fresh table. No copies of unrelated grants, event queues,
    // callbacks, service conversations or foreign directory descriptors.
    files = vfs::create_files();
    if (!files)
        return -TU_ENOMEM;
    for (int i = 0; i < 3; ++i) {
        const auto& slot = stdio[i];
        long fd;
        if (!slot.file || slot.close_on_exec) {
            fd = vfs::open(*files, p.filesystem->root, "/dev/null", i ? TU_O_WRONLY : TU_O_RDONLY,
                           &target, false, 0666, 0022, false, p.filesystem->mounts);
        } else {
            vfs::Descriptor live{};
            if (auto error = vfs::pin_description(*p.files, i, slot.rights, live))
                return error;
            const bool match = live.file == slot.file && !live.close_on_exec;
            vfs::put(live.file);
            if (!match)
                return -TU_ESTALE;
            fd = vfs::install_reference(*files, *slot.file, false, slot.rights);
        }
        if (fd != i)
            return fd < 0 ? fd : -TU_EIO;
    }

    const struct {
        const char* key;
        const char* value;
    } environment[] = {{"HOME=", home},
                       {"SHELL=", shell},
                       {"USER=", peer.name},
                       {"LOGNAME=", peer.name},
                       {"PATH=", TUNIX_ACCOUNT_PATH}};

    for (auto& variable : environment)
        if (auto error = args.environment(variable.key, variable.value))
            return error;
    char number[16];
    const long users = ipc::install_account_directory(*files, false);
    if (users < 0)
        return users;
    if (auto error = args.environment("TUNIX_USER_FD=", descriptor_text(number, users)))
        return error;
    if (storage >= 0) {
        const long fd = ipc::retain_storage_directory(*files, storage);
        if (fd < 0)
            return fd;
        if (auto error = args.environment("TUNIX_STORAGE_FD=", descriptor_text(number, fd)))
            return error;
    }
    return 0;
}

long AccountLaunch::script(const vfs::Image& source, char (&alias)[32]) {
    if (!vfs::permitted(*entry->node, target, 4))
        return -TU_EACCES;
    const auto fd = vfs::install_launch_image(*files, entry, source, false);
    if (fd < 0)
        return fd;
    char number[16];
    const char* text = descriptor_text(number, fd);
    __builtin_memcpy(alias, "/dev/fd/", 8);
    __builtin_memcpy(alias + 8, text, string_bytes(text));
    return 0;
}

long AccountLaunch::monitor(vfs::Image& source) {
    // Only the immutable embedded login worker runs this setup, already at
    // target credentials. It cannot switch again using this exec decision.
    const auto fd = vfs::install_launch_image(*files, entry, source, true);
    if (fd < 0)
        return fd;
    char number[16];
    const char* text = descriptor_text(number, fd);
    constexpr char marker[] = "tunix-account-pty";
    const auto prefix = sizeof(marker) + string_bytes(text);
    if (auto error = args.reserve(args.used + prefix, args.argc + args.envc + 2))
        return error;
    __builtin_memmove(args.data + prefix, args.data, args.used);
    __builtin_memcpy(args.data, marker, sizeof(marker));
    __builtin_memcpy(args.data + sizeof(marker), text, string_bytes(text));
    args.used += prefix;
    args.argc += 2;
    source = vfs::Image(tunix_login_start, tunix_login_end, {}, true);
    return 0;
}
}
