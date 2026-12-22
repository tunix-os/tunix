// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// Private to userspace.cpp. Reuse the ordinary ELF loader, task preparation
// and wait publication. No unconfined fork child or user trampoline exists.
namespace {
struct WorkerLaunch {
    confinement::Domain* domain = nullptr;
    Process* child = nullptr;
    Workload* group = nullptr;
    workload::Controller* controller = nullptr;

    ~WorkerLaunch() {
        workload::put(group);
        workload::release_controller(controller);
        if (child)
            remove_process(*child);
        if (domain) {
            confinement::leave(*domain);
            confinement::put(*domain);
        }
    }
};

long worker_image(Process& parent, int fd, Image& image) {
    vfs::File* file = nullptr;
    if (auto error = vfs::get(*parent.files, fd, TU_RIGHT_EXEC | TU_RIGHT_TRANSFER, file))
        return error;
    const auto authority = credentials(parent);
    const auto error =
        vfs::launch_executable(*file) ? -TU_EPERM : vfs::executable_image(*file, image, &authority);
    vfs::put(file);
    return error;
}

template <class T> bool worker_vector(const T* entries, size_t count) {
    return !count ||
           (count <= SIZE_MAX / sizeof(T) && valid_range(uintptr_t(entries), count * sizeof(T)));
}

long spawn_worker(Process& parent, uintptr_t address, uintptr_t policy) {
    tunix_worker request{};
    // Snapshot the original v1 prefix exactly once. An older caller's
    // buffer may end at a page boundary, before the hostname extension.
    constexpr auto prefix = __builtin_offsetof(tunix_worker, hostname);
    if (!copy_from(*parent.space, &request, address, prefix))
        return -TU_EFAULT;
    if (request.size == sizeof(request)) {
        if (!copy_from(*parent.space, &request.hostname, address + prefix,
                       sizeof(request.hostname)))
            return -TU_EFAULT;
    } else if (request.size != prefix)
        return -TU_EINVAL;
    if (request.version != TU_CONFINEMENT_VERSION || (request.flags & ~TU_WORKER_ROOT_FD) ||
        ((request.flags & TU_WORKER_ROOT_FD) &&
         (request.mounts < 0 || !(request.allowed & TU_ALLOW_PATHS))) ||
        (request.allowed & ~TU_ALLOW_ALL) || request.interpreter < -1 ||
        (request.interpreter == -1 && request.library_count))
        return -TU_EINVAL;
    if (!worker_vector(request.descriptors, request.descriptor_count) ||
        !worker_vector(request.libraries, request.library_count))
        return -TU_EFAULT;
    ImageGuard guard(parent);
    if (!guard)
        return -TU_EINTR;
    const auto needed = TU_ALLOW_CHILDREN | TU_ALLOW_EXEC | request.allowed |
                        (request.descriptor_count ? TU_ALLOW_SEND_FDS : 0);
    if (!confinement::allows(parent, needed) || parent.space->cap_generation ||
        parent.space->remote_session || parent.account_launch || parent.secure_exec ||
        service_role(parent) != service_image::Role::none || !device::may_fork(parent))
        return -TU_EPERM;

    // Resolve all executable sources in the caller's authority. No script
    // expansion or set-ID transition is part of this descriptor-only API.
    Image program, interpreter;
    if (auto error = worker_image(parent, request.executable, program))
        return error;
    if (request.interpreter != -1)
        if (auto error = worker_image(parent, request.interpreter, interpreter))
            return error;
    WorkerLaunch launch;
    if (auto error = confinement::create(parent, request, launch.domain))
        return error;
    task_resource::Error failure;
    if (policy) {
        // A worker job stays inside the supervising application. Only
        // an unconfined launcher can create a fresh application root.
        auto* outer = parent.controller;
        if (!outer && (confinement::active(parent) || capability_mode(parent)))
            return -TU_EPERM;
        tunix_workload_limits limits{};
        if (auto error = workload::read_limits(parent, policy, limits, outer))
            return error;
        if (!parent.workload_gate.lock())
            return -TU_EINTR;
        launch.group = outer ? workload::create_job(*parent.workload_group)
                             : workload::create_app(*parent.workload_group,
                                                    credentials(parent).user.effective);
        parent.workload_gate.unlock();
        if (!launch.group)
            return -TU_ENOMEM;
        launch.controller = workload::create_controller(*launch.group, limits, outer);
        if (!launch.controller)
            return -TU_ENOMEM;
    }
    launch.child = prepare_process(&parent, 0, &failure, nullptr, launch.domain, launch.group,
                                   launch.controller);
    if (!launch.child)
        return failure == task_resource::Error::memory ? -TU_ENOMEM : -TU_EAGAIN;
    auto& child = *launch.child;
    child.ceiling = request.allowed;
    if (request.allowed & (TU_ALLOW_NETWORK | TU_ALLOW_RESOLVE))
        child.network_context = parent.network_context;
    if (auto error = confinement::private_filesystem(child, parent, request))
        return error;
    const auto slots = child.resource_limits.nofile.current;
    if (request.descriptor_count > slots)
        return -TU_EMFILE;
    for (size_t i = 0; i < request.descriptor_count; ++i) {
        tunix_worker_fd fd{};
        if (!copy_from(*parent.space, &fd, uintptr_t(request.descriptors) + i * sizeof(fd),
                       sizeof(fd)))
            return -TU_EFAULT;
        if (fd.target < 0 || unsigned(fd.target) >= slots)
            return -TU_EBADF;
        if (auto error =
                vfs::delegate_worker(*parent.files, fd.source, *child.files, fd.target, fd.rights))
            return error;
    }
    const auto limit = child.resource_limits.stack.current;
    Arguments args(tunix_exec_arguments_limit(limit));
    if (auto error =
            arguments(*parent.space, uintptr_t(request.argv), uintptr_t(request.environment), args))
        return error;
    x86::InterruptFrame frame{};
    uintptr_t tls;
    long error;
    child.space = load(program, frame, tls, &child.credentials, service_image::Role::none, &error,
                       false, child.filesystem->mounts, limit, true, nullptr, nullptr,
                       parent.space->jit_disabled || !(request.allowed & TU_ALLOW_JIT),
                       request.interpreter == -1 ? nullptr : &interpreter, true, child.controller);
    if (!child.space)
        return error;
    child.space->thp_disabled = unsigned(thp_control(*parent.space, false));
    if (auto setup = initial_stack(*child.space, frame, args, child.credentials, false, limit))
        return setup;
    child.observed_args_flags = observe_arguments(child.observed_args, args);
    const char* name = args.data;
    for (const char* at = name; *at; ++at)
        if (*at == '/')
            name = at + 1;
    size_t length = 0;
    while (length + 1 < sizeof(child.observed_name) && name[length]) {
        child.observed_name[length] = name[length];
        ++length;
    }
    child.observed_name[length] = 0;
    child.executed = true;
    child.descriptor.root = child.space->root;
    process::set_address_space(*child.kernel_owner, child.descriptor);
    auto* task = prepare_task(child, frame, nullptr, false, &failure);
    if (!task)
        return failure == task_resource::Error::memory ? -TU_ENOMEM : -TU_EAGAIN;
    if (__atomic_load_n(&parent.dying, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&child.dying, __ATOMIC_ACQUIRE)) {
        discard_task(*task);
        return -TU_EINTR;
    }

    // No fallible operation after this point. The child may exit and be
    // collected immediately, so save the return value before making it live.
    const auto pid = child.pid;
    task->thread->machine.fs_base = tls;
    launch.child = nullptr;
    workload::start(child);
    job_lifecycle(child);
    __atomic_store_n(&task->visible, true, __ATOMIC_RELEASE);
    thread::start(*task->thread);
    return pid;
}
}
