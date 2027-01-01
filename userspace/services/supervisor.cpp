// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <tunix/internal/doh.h>
#include <tunix/storage_service.h>
#include <tunix/audio_protocol.h>
#include <tunix/device_launch.h>
#include <tunix/internal/device_control.h>
#include "supervisor.hpp"
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

namespace service {
namespace {
uint64_t now() {
    timespec value{};
    clock_gettime(CLOCK_MONOTONIC, &value);
    return uint64_t(value.tv_sec) * 1000000000 + value.tv_nsec;
}

void tick() {
    const timespec delay{0, 1000000};
    nanosleep(&delay, nullptr);
}

int fail(int error) {
    errno = error;
    return -1;
}
}

bool Retry::due(const Supervisor& child) {
    if (child.pid() > 0)
        return false;
    const uint64_t time = now();
    if (time < after)
        return false;
    if (time - previous > 60000000000ull)
        delay = 0;
    previous = time;
    delay = delay == 0 ? 1 : delay < 16 ? delay * 2 : delay;
    after = time + 1000000000ull * delay;
    return true;
}

int Retry::timeout(const Supervisor& child) const {
    if (child.pid() > 0)
        return -1;
    const auto time = now();
    return time >= after ? 0 : int((after - time + 999999) / 1000000);
}

void Supervisor::close_pipes() {
    if (launch_.stop >= 0) {
        close(launch_.stop);
        launch_.stop = -1;
    }
    if (launch_.ready >= 0) {
        close(launch_.ready);
        launch_.ready = -1;
    }
}

Supervisor::~Supervisor() {
    stop();
    if (launch_.scope >= 0) {
        close(launch_.scope);
    }
}

bool Supervisor::collected(int pid, int status) {
    if (pid <= 0 || pid != launch_.pid) {
        return false;
    }
    status_ = status;
    launch_.pid = -1;
    close_pipes();
    return true;
}

int Supervisor::reap() {
    if (launch_.pid < 0) {
        return 1;
    }
    const auto pid = waitpid(launch_.pid, &status_, WNOHANG);
    if (pid < 0) {
        return -1;
    }
    if (!pid) {
        return 0;
    }
    collected(pid, status_);
    return 1;
}

int Supervisor::stop(unsigned grace_ms) {
    if (launch_.pid < 0) {
        return 0;
    }
    close_pipes();
    const auto deadline = now() + uint64_t(grace_ms) * 1000000;
    for (;;) {
        const auto result = reap();
        if (result) {
            return result < 0 ? -1 : 0;
        }
        if (now() >= deadline) {
            break;
        }
        tick();
    }
    if (kill(launch_.pid, SIGKILL) && errno != ESRCH) {
        return -1;
    }
    // The grace period is bounded; final wait still obeys kernel retirement.
    int result;
    do {
        result = waitpid(launch_.pid, &status_, 0);
    } while (result < 0 && errno == EINTR);
    if (result < 0) {
        return -1;
    }
    launch_.pid = -1;
    return 0;
}

int Supervisor::start(unsigned timeout_ms, int user_scope, int device_index) {
    if (launch_.pid >= 0) {
        return fail(EBUSY);
    }
    const auto deadline = now() + uint64_t(timeout_ms) * 1000000;
    tunix_service_launch next{};
    for (;;) {
        const tunix_storage_launch storage{TUNIX_STORAGE_SERVICE_VERSION, sizeof(storage),
                                           user_scope, launch_.scope};
        const auto result =
            role_ == TU_ROLE_STORAGE ? tunix_service_start_storage(&storage, &next)
            : (role_ == TU_ROLE_COMPATIBILITY || role_ == TU_ROLE_STREAM || role_ == TU_ROLE_USER ||
               role_ == TU_ROLE_DEVICE || role_ == TU_ROLE_AUDIO ||
               role_ == TU_ROLE_USB_AUDIO_DRIVER || role_ == TU_ROLE_DOH)
                ? (launch_.scope < 0 ? tunix_service_start_provider(role_, &next)
                                     : tunix_service_restart_provider(role_, launch_.scope, &next))
            : (device_index >= 0 && launch_.scope < 0)
                ? tunix_service_start_device_at(role_, device_index, &next)
                : (launch_.scope < 0 ? tunix_service_start_device(role_, &next)
                                     : tunix_service_restart_device(role_, launch_.scope, &next));
        if (!result) {
            break;
        }
        if ((errno != EAGAIN && errno != EBUSY) || now() >= deadline) {
            return -1;
        }
        tick(); // Reaping can precede final role pins and group/device retirement.
    }
    launch_ = next;
    for (;;) {
        const auto time = now();
        const auto ms = time >= deadline ? 0 : (deadline - time + 999999) / 1000000;
        pollfd ready{launch_.ready, POLLIN, 0};
        const auto result = poll(&ready, 1, ms > INT32_MAX ? INT32_MAX : int(ms));
        if (result < 0 && errno == EINTR) {
            continue;
        }
        char byte = 0;
        const bool received = result > 0 && read(launch_.ready, &byte, 1) == 1;
        const bool restricted = role_ == TU_ROLE_DEVICE && byte == TU_DEVM_READY_RESTRICTED;
        if (received && (byte == 1 || restricted)) {
            if (restricted) {
                constexpr char warning[] =
                    "init: device-srv rejected rule generation; retaining existing decisions\n";
                write(1, warning, sizeof(warning) - 1);
            }
            close(launch_.ready);
            launch_.ready = -1;
            return 0;
        }
        const int error = result == 0 ? ETIMEDOUT : result < 0 ? errno : EIO;
        stop(0);
        return fail(error);
    }
}
}
