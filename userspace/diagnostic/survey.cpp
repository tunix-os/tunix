// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <tunix.h>
#include <tunix/crypto/sha256.hpp>
#include <tunix/kernel_log.h>
#include <tunix/power.h>
#include <tunix/service.h>
#include <tunix/sync.h>
#include <poll.h>
#include <stdio.h>
#include <sys/random.h>
#include <string.h>
#include "../init/shutdown.hpp"

int activate_fstab_root();

namespace {
constexpr const char* reports = "/surveys";

bool write_all(int fd, const void* input, size_t bytes) {
    auto* cursor = static_cast<const char*>(input);
    while (bytes) {
        const auto written = write(fd, cursor, bytes);
        if (written < 0 && errno == EINTR)
            continue;
        if (written <= 0)
            return false;
        cursor += written;
        bytes -= size_t(written);
    }
    return true;
}

[[noreturn]] void stop(const char* message) {
    dprintf(2, "Tunix survey stopped. %s\r\n", message);
    for (;;)
        poll(nullptr, 0, -1);
}

// Storage can be the device whose ownership we are investigating. Recover
// the relevant early lines from RAM on the final screen in that case.
void show_boot_storage() {
    const int fd = tunix_log_open(TU_LOG_BOOT_TRACE);
    if (fd < 0)
        return;
    FILE* trace = fdopen(fd, "r");
    if (!trace) {
        close(fd);
        return;
    }
    char line[512];
    while (fgets(line, sizeof(line), trace))
        if (strstr(line, "[handoff]") || strstr(line, " usb-storage:") || strstr(line, " root:") ||
            (strstr(line, " xhci:") && strstr(line, "[error]")) ||
            (strstr(line, "handoff:") && !strstr(line, "bus master "))) {
            line[strcspn(line, "\r\n")] = 0;
            dprintf(2, "%s\r\n", line);
        }
    fclose(trace);
}

int create(int directory, const char* name) {
    return openat(directory, name, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
}

bool finish(int fd, bool okay) {
    if (okay)
        okay = fsync(fd) == 0;
    return close(fd) == 0 && okay;
}

bool write_text(int directory, const char* name, const char* text) {
    const int fd = create(directory, name);
    return fd >= 0 && finish(fd, write_all(fd, text, strlen(text)));
}

bool take_trace(int directory) {
    const int trace = tunix_log_open(TU_LOG_BOOT_TRACE);
    if (trace < 0)
        return false;
    const int file = create(directory, "boot-transcript.txt");
    bool okay = file >= 0;
    char buffer[4096];
    while (okay) {
        const auto amount = read(trace, buffer, sizeof(buffer));
        if (amount < 0 && (errno == EINTR || errno == EAGAIN))
            continue;
        if (amount <= 0) {
            okay = amount == 0;
            break;
        }
        okay = write_all(file, buffer, size_t(amount));
    }
    close(trace);
    return file >= 0 && finish(file, okay);
}

bool observe(int directory, const char* destination, const char* program, const char* option) {
    const int file = create(directory, destination);
    if (file < 0)
        return false;
    const auto child = fork();
    if (!child) {
        if (dup2(file, 1) < 0)
            _exit(126);
        const char* arguments[]{program, option, nullptr};
        execve(program, const_cast<char* const*>(arguments), nullptr);
        _exit(127);
    }
    int status = 0;
    int waited = -1;
    if (child > 0) {
        do {
            waited = waitpid(child, &status, 0);
        } while (waited < 0 && errno == EINTR);
    }
    return finish(file,
                  child > 0 && waited == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

bool checksum(int directory, int sums, const char* name) {
    const int file = openat(directory, name, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (file < 0)
        return false;
    tunix::crypto::Sha256 hash;
    hash.init();
    char buffer[4096];
    long amount;
    do {
        amount = read(file, buffer, sizeof(buffer));
        if (amount > 0)
            hash.update(buffer, size_t(amount));
    } while (amount > 0 || (amount < 0 && errno == EINTR));
    const bool closed = close(file) == 0;
    if (amount < 0 || !closed)
        return false;
    uint8_t digest[32];
    hash.finish(digest);
    char line[128];
    constexpr char hex[] = "0123456789abcdef";
    for (unsigned i = 0; i < sizeof(digest); ++i) {
        line[i * 2] = hex[digest[i] >> 4];
        line[i * 2 + 1] = hex[digest[i] & 15];
    }
    snprintf(line + 64, sizeof(line) - 64, "  %s\n", name);
    return write_all(sums, line, strlen(line));
}

struct Query {
    const char* file;
    const char* binary;
    const char* option;
};

constexpr Query queries[]{
    {"lscpu.json", "/recovery/bin/lscpu", "--json"},
    {"lspci.json", "/recovery/bin/lspci", "--json"},
    {"lsblk.json", "/recovery/bin/lsblk", "--json"},
    {"lsusb.json", "/recovery/bin/lsusb", "--json"},
    {"dmesg.txt", "/recovery/bin/dmesg", "--color=never"},
};
}

extern "C" int main(int argc, char**, char**) {
    if (argc != 1 || getpid() != 1 || tunix_service_role() != TU_ROLE_INIT)
        stop("Signed init identity is required.");
    dprintf(1, "Tunix survey is locating the results partition.\r\n");
    if (activate_fstab_root()) {
        if (tunix_power(TU_POWER_TAKE_REQUEST) > 0) {
            powerdown::users();
            powerdown::finish();
        }
        dprintf(2, "Tunix survey root admission: %s.\r\n", strerror(errno));
        show_boot_storage();
        stop("Could not admit the results partition. Capture the screen and run the Linux entry.");
    }

    const int parent = open(reports, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    uint64_t identity;
    ssize_t random_bytes;
    do {
        random_bytes = getrandom(&identity, sizeof(identity), 0);
    } while (random_bytes < 0 && errno == EINTR);
    if (parent < 0 || random_bytes != sizeof(identity))
        stop("Could not open or name a report.");
    char name[32];
    snprintf(name, sizeof(name), "tunix-%016llx", (unsigned long long)identity);
    if (mkdirat(parent, name, 0700))
        stop("Could not create an exclusive report directory.");
    const int directory = openat(parent, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (directory < 0 || !take_trace(directory))
        stop("Could not save the kernel boot transcript.");

    char manifest[1024];
    int used = snprintf(manifest, sizeof(manifest),
                        "format=1\nos=tunix\nphase=tunix-managed-platform\nusable_waits=%llu\n",
                        (unsigned long long)tunix_sync_usable_waits());
    for (const auto& query : queries) {
        const bool complete = observe(directory, query.file, query.binary, query.option);
        used += snprintf(manifest + used, sizeof(manifest) - size_t(used), "%s %s\n", query.file,
                         complete ? "ok" : "unavailable-or-partial");
    }
    if (!write_text(directory, "manifest", manifest))
        stop("Could not save the manifest.");
    const int sums = create(directory, "SHA256SUMS");
    if (sums < 0)
        stop("Could not create the checksum file.");
    bool okay =
        checksum(directory, sums, "manifest") && checksum(directory, sums, "boot-transcript.txt");
    for (const auto& query : queries)
        okay = checksum(directory, sums, query.file) && okay;
    if (!finish(sums, okay) || fsync(directory) || fsync(parent) ||
        !write_text(directory, "COMPLETE", "tunix survey complete\n") || fsync(directory) ||
        close(directory) || close(parent))
        stop("Could not complete or synchronize the report.");

    dprintf(1, "Tunix survey saved /surveys/%s. Powering off.\r\n", name);
    if (tunix_power(TU_POWER_OFF) || tunix_power(TU_POWER_TAKE_REQUEST) != TU_POWER_OFF)
        stop("Report is saved. Firmware power-off was unavailable.");
    powerdown::users();
    powerdown::finish();
}
