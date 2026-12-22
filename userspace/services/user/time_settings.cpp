// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "time_settings.hpp"
#include "../../libc/timezone_data.hpp"
#include <tunix/internal/time_config.hpp>
#include <stdio.h>
#include <time.h>

namespace service::users {
namespace {
using namespace tunix::time_config;
constexpr char down[] = "/etc/sv/sntp/down";
constexpr char service[] = "/etc/service/sntp";

// A status file can outlive its supervisor. Opening the ok FIFO confirms
// there is a live reader. Never send data to an unexpected file type.
struct Descriptor {
    int fd = -1;

    ~Descriptor() {
        if (fd >= 0)
            close(fd);
    }

    int fifo(const char* path) {
        fd = open(path, O_WRONLY | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW);
        if (fd < 0)
            return errno;
        struct stat st{};
        if (fstat(fd, &st))
            return errno;
        return S_ISFIFO(st.st_mode) && !st.st_uid && !(st.st_mode & 0022) ? 0 : EPERM;
    }
};

struct Supervisor {
    bool running = false;
    bool stopped = false;

    int read_status() {
        unsigned char data[20];
        Descriptor file{
            open("/etc/sv/sntp/supervise/status", O_RDONLY | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW)};
        if (file.fd < 0)
            return errno;
        struct stat st{};
        if (fstat(file.fd, &st))
            return errno;
        if (!S_ISREG(st.st_mode) || st.st_uid || (st.st_mode & 0022))
            return EPERM;
        const auto n = read(file.fd, data, sizeof(data));
        if (n != sizeof(data))
            return n < 0 ? errno : EIO;
        // runsv 2.3.1 supervise/status: wanted state at 17, TERM in flight
        // at 18, lifecycle at 19 (0 down, 1 running, 2 finish hook).
        running = data[17] == 'u' && !data[18] && data[19] == 1;
        stopped = data[17] == 'd' && data[19] == 0;
        return 0;
    }

    int change(bool start) {
        Descriptor control;
        if (int error = control.fifo("/etc/sv/sntp/supervise/control"))
            return error;
        const auto sent = write(control.fd, start ? "u" : "d", 1);
        if (sent != 1)
            return sent < 0 ? errno : EIO;
        // A queued stop is not retirement. A late network reply must never
        // step the clock after the operator has set it manually.
        timespec began{};
        if (clock_gettime(CLOCK_MONOTONIC, &began))
            return errno;
        for (;;) {
            if (int error = read_status())
                return error;
            if (start ? running : stopped)
                return 0;
            timespec now{};
            if (clock_gettime(CLOCK_MONOTONIC, &now))
                return errno;
            const auto elapsed = now.tv_sec - began.tv_sec;
            if (elapsed > 3 || (elapsed == 3 && now.tv_nsec >= began.tv_nsec))
                return ETIMEDOUT;
            const timespec delay{0, 20000000};
            nanosleep(&delay, nullptr);
        }
    }
};

// Stage all new data before quiescing SNTP. Each name is replaced atomically.
// The enclosing worker gate excludes other settings transactions. No external
// editor is permitted to select temporary or destination paths.
struct Replacement {
    const char* temporary;
    const char* path;
    bool prepared = false;

    ~Replacement() {
        if (prepared)
            unlink(temporary);
    }

    int zone(const char* name) {
        char target[sizeof(database) + TUNIX_ZONE_BYTES];
        strcpy(target, database);
        strcat(target, name);
        if (unlink(temporary) && errno != ENOENT)
            return errno;
        if (symlink(target, temporary))
            return errno;
        prepared = true;
        return 0;
    }

    int file(const char* text) {
        if (unlink(temporary) && errno != ENOENT)
            return errno;
        Descriptor file{
            open(temporary, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC | O_NOFOLLOW, 0644)};
        if (file.fd < 0)
            return errno;
        prepared = true;
        size_t left = strlen(text);
        while (left) {
            const auto n = write(file.fd, text, left);
            if (n > 0) {
                text += n;
                left -= n;
            } else if (!n || errno != EINTR) {
                return n ? errno : EIO;
            }
        }
        return fchmod(file.fd, 0644) || fsync(file.fd) ? errno : 0;
    }

    int commit() {
        if (prepared && rename(temporary, path))
            return errno;
        prepared = false;
        return 0;
    }
};

bool same(const tunix_time_settings& a, const tunix_time_settings& b) {
    return a.hours == b.hours && a.automatic == b.automatic && !strcmp(a.server, b.server) &&
           !strcmp(a.zone, b.zone);
}
} // namespace

int read_time_settings(tunix_time_settings& out, uint32_t& status) {
    out = {};
    status &= ~(TU_SETTINGS_MANAGED | TU_SETTINGS_SUPERVISED | TU_SETTINGS_RUNNING);
    if (const int error = read_preferences(out))
        return error;
    char target[sizeof(database) + sizeof(out.zone)];
    const auto length = readlink(localtime_path, target, sizeof(target));
    if (length < 0) {
        if (errno != ENOENT)
            return errno; // Do not replace an unrecognized administrator-owned file.
        strcpy(out.zone, "UTC");
    } else {
        const size_t prefix = sizeof(database) - 1;
        if (size_t(length) <= prefix || size_t(length) >= prefix + sizeof(out.zone) ||
            memcmp(target, database, prefix))
            return EINVAL;
        target[length] = 0;
        if (!zone_name(target + prefix))
            return EINVAL;
        strcpy(out.zone, target + prefix);
    }
    // No runit package is a supported installation, with a manual clock.
    struct stat st{};
    if (stat(service, &st))
        return errno == ENOENT ? 0 : errno;
    // Do not edit one job's down file while talking to a different one.
    struct stat target_job{};
    if (stat("/etc/sv/sntp", &target_job))
        return errno;
    if (!S_ISDIR(st.st_mode) || st.st_uid || (st.st_mode & 0022) ||
        st.st_dev != target_job.st_dev || st.st_ino != target_job.st_ino)
        return EPERM;
    status |= TU_SETTINGS_MANAGED;
    if (lstat(down, &st)) {
        if (errno != ENOENT)
            return errno;
        out.automatic = 1;
    } else if (!S_ISREG(st.st_mode) || st.st_uid) {
        return EPERM;
    }
    Descriptor ok;
    Supervisor supervisor;
    if (!ok.fifo("/etc/sv/sntp/supervise/ok") && !supervisor.read_status()) {
        status |= TU_SETTINGS_SUPERVISED;
        if (supervisor.running)
            status |= TU_SETTINGS_RUNNING;
    }
    return 0;
}

int apply_time_settings(const tunix_time_settings& original, const tunix_settings_request& request,
                        uint32_t& status) {
    const auto& value = request.time;
    if (!zone_name(value.zone) || !server_name(value.server) ||
        (value.hours != 12 && value.hours != 24) || value.automatic > 1 || request.set_clock > 1 ||
        (request.set_clock && value.automatic) || (!request.set_clock && request.utc_seconds) ||
        request.utc_seconds < 0 || uint64_t(request.utc_seconds) > UINT64_MAX / 1000000000)
        return EINVAL;
    tunix_time_settings current{};
    if (int error = read_time_settings(current, status))
        return error;
    if (!same(current, original))
        return ESTALE;
    const bool server = strcmp(value.server, current.server);
    const bool toggle = value.automatic != current.automatic;
    const bool supervised = status & TU_SETTINGS_SUPERVISED;
    const bool restart = server && value.automatic;
    if (!supervised && (toggle || restart || (request.set_clock && (status & TU_SETTINGS_MANAGED))))
        return ENOTCONN;

    Replacement zone{"/etc/.localtime.new", localtime_path};
    Replacement config{"/etc/.time.conf.new", TUNIX_TIME_CONFIG};
    Replacement disable{"/etc/sv/sntp/.down.new", down};
    if (strcmp(value.zone, current.zone)) {
        if (int error = tunix::timezone::validate_installed_zone(value.zone))
            return error;
        if (int error = zone.zone(value.zone))
            return error;
    }
    if (server || current.hours != value.hours) {
        char text[sizeof("format=24\nserver=\n") + TUNIX_NTP_BYTES];
        snprintf(text, sizeof(text), "format=%u\nserver=%s\n", value.hours, value.server);
        if (int error = config.file(text))
            return error;
    }
    if (toggle && !value.automatic)
        if (int error = disable.file(""))
            return error;

    status |= TU_SETTINGS_RELOAD;
    Supervisor supervisor;
    // A display-only change must not disturb a manually stopped supervisor.
    // A manual step needs positive confirmation even when 'down' already exists.
    // An operator can start the client with sv even if the boot policy is
    // disabled. Always retire the old process before changing its live server.
    const bool stop = supervised && (request.set_clock || (toggle && !value.automatic) || restart);
    if (stop)
        if (int error = supervisor.change(false))
            return error;
    int error = config.commit();
    if (!error)
        error = zone.commit();
    if (!error && toggle)
        error = value.automatic ? (unlink(down) ? errno : 0) : disable.commit();
    if (error) {
        if (stop && current.automatic)
            (void)supervisor.change(true);
        return error;
    }
    if (value.automatic && (restart || toggle))
        if (int result = supervisor.change(true))
            return result;
    if (request.set_clock) {
        const timespec target{request.utc_seconds, 0};
        if (clock_settime(CLOCK_REALTIME, &target))
            return errno;
    }
    status &= ~TU_SETTINGS_RELOAD;
    return 0;
}
} // namespace service::users
