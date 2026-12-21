// Unicast client adapted from Toybox 0.8.15 toys/net/sntp.c.
// Copyright 2019 Rob Landley <rob@landley.net>
//
// Permission to use, copy, modify, and/or distribute this software for any
// purpose with or without fee is hereby granted.
//
// THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
// WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
// MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
// ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
// WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
// ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
// OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.

#include <errno.h>
#include <netdb.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <tunix/internal/time_config.hpp>
#include <time.h>
#include <unistd.h>

namespace {
constexpr uint64_t second = 1000000000;
constexpr int64_t ntp_epoch = 2208988800; // Seconds between 1900 and 1970.
constexpr time_t fallback_pivot = 1767225600; // 2026-01-01, when the RTC is unavailable.
constexpr unsigned packet_bytes = 48;

struct Sample {
    uint64_t utc_ns{};
    uint64_t received_ns{};
    uint64_t delay_ns{};
};

bool monotonic(uint64_t& ns) {
    timespec time{};
    if (clock_gettime(CLOCK_MONOTONIC, &time))
        return false;
    ns = uint64_t(time.tv_sec) * second + time.tv_nsec;
    return true;
}

void encode(uint8_t* field, uint64_t value) {
    for (unsigned i = 0; i != 8; ++i)
        field[i] = value >> ((7 - i) * 8);
}

uint64_t decode(const uint8_t* field) {
    uint64_t value = 0;
    for (unsigned i = 0; i != 8; ++i)
        value = value << 8 | field[i];
    return value;
}

// Unfold the 32-bit seconds field to the era nearest the local RTC. As in
// Toybox, conversions preserve the binary fraction through the 2036 rollover.
bool unix_time(uint64_t stamp, time_t pivot, uint64_t& ns) {
    const auto reference = pivot + ntp_epoch;
    const auto delta = int32_t(uint32_t(stamp >> 32) - uint32_t(reference));
    const auto seconds = pivot + delta;
    const auto fraction = (uint64_t(uint32_t(stamp)) * second) >> 32;
    if (seconds < 0 || uint64_t(seconds) > (UINT64_MAX - fraction) / second)
        return false;
    ns = uint64_t(seconds) * second + fraction;
    return true;
}

bool exchange(int fd, Sample& result) {
    uint64_t origin;
    if (getentropy(&origin, sizeof(origin)))
        return false;
    origin |= 1; // A nonzero unpredictable transmit cookie, echoed by the server.
    uint8_t packet[packet_bytes]{0xe3}; // Leap unknown, version 4, client mode.
    packet[2] = 10;
    encode(packet + 40, origin);
    uint64_t sent;
    if (!monotonic(sent) || send(fd, packet, sizeof(packet), 0) != sizeof(packet))
        return false;
    for (;;) {
        uint64_t current;
        if (!monotonic(current) || current - sent >= 3 * second)
            return false;
        const int milliseconds = int((3 * second - (current - sent) + 999999) / 1000000);
        pollfd input{fd, POLLIN, 0};
        const int ready = poll(&input, 1, milliseconds);
        if (ready < 0 && errno == EINTR)
            continue;
        if (ready <= 0 || !(input.revents & POLLIN))
            return false;
        // Read the fixed header, allowing later extension fields to be ignored.
        const auto bytes = recv(fd, packet, sizeof(packet), 0);
        if (bytes < 0 && (errno == EINTR || errno == EAGAIN))
            continue;
        if (bytes < 0 || !monotonic(current))
            return false;
        if (bytes < packet_bytes || current - sent >= 3 * second)
            continue;
        const unsigned version = (packet[0] >> 3) & 7;
        if ((packet[0] >> 6) == 3 || (version != 3 && version != 4) ||
            (packet[0] & 7) != 4 || !packet[1] || packet[1] > 15 ||
            decode(packet + 24) != origin)
            continue;
        const auto arrived = decode(packet + 32), transmitted = decode(packet + 40);
        if (!arrived || !transmitted)
            continue;
        const auto processing_ticks = int64_t(transmitted - arrived);
        if (processing_ticks < 0)
            continue;
        const uint64_t processing = (static_cast<unsigned __int128>(processing_ticks) * second) >> 32;
        const auto elapsed = current - sent;
        if (processing > elapsed)
            continue;
        const auto wall = time(nullptr);
        uint64_t transmit_ns;
        if (!unix_time(transmitted, wall < 0 ? fallback_pivot : wall, transmit_ns))
            continue;
        // Account for server processing before estimating one-way transit.
        // A monotonic interval works even during a concurrent UTC step.
        const auto delay = elapsed - processing;
        if (delay / 2 > UINT64_MAX - transmit_ns)
            continue;
        result = {transmit_ns + delay / 2, current, delay};
        return true;
    }
}

bool query(const char* server, const char* port, int family, Sample& result) {
    addrinfo hints{};
    hints.ai_family = family;
    hints.ai_socktype = SOCK_DGRAM;
    hints.ai_protocol = IPPROTO_UDP;
    hints.ai_flags = AI_NUMERICSERV;
    addrinfo* addresses = nullptr;
    if (const auto error = getaddrinfo(server, port, &hints, &addresses)) {
        fprintf(stderr, "sntp: %s: %s\n", server, gai_strerror(error));
        return false;
    }
    bool received = false;
    for (auto* address = addresses; address && !received; address = address->ai_next) {
        const int fd = socket(address->ai_family, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, IPPROTO_UDP);
        if (fd < 0)
            continue;
        // Connected UDP admits replies only from the selected address and port.
        received = !connect(fd, address->ai_addr, address->ai_addrlen) && exchange(fd, result);
        close(fd);
    }
    freeaddrinfo(addresses);
    if (!received)
        fprintf(stderr, "sntp: no usable reply from %s\n", server);
    return received;
}

bool report(const char* server, const Sample& sample, bool step, bool quiet) {
    if (step) {
        uint64_t current;
        if (!monotonic(current) || current - sample.received_ns > UINT64_MAX - sample.utc_ns)
            return false;
        const auto corrected = sample.utc_ns + (current - sample.received_ns);
        const timespec target{time_t(corrected / second), long(corrected % second)};
        if (clock_settime(CLOCK_REALTIME, &target)) {
            perror("sntp clock_settime");
            return false;
        }
    }
    if (!quiet) {
        const time_t seconds = sample.utc_ns / second;
        char label[32];
        tm calendar{};
        if (!gmtime_r(&seconds, &calendar) || !strftime(label, sizeof(label), "%Y-%m-%dT%H:%M:%S", &calendar))
            return false;
        printf("%s.%09lluZ  delay %.3f ms  %s\n", label,
               (unsigned long long)(sample.utc_ns % second), double(sample.delay_ns) / 1000000, server);
        fflush(stdout);
    }
    return true;
}
}

int sntp_main(int argc, char** argv) {
    const char* port = "123";
    int family = AF_UNSPEC;
    bool step = false, periodic = false, quiet = false;
    for (int option; (option = getopt(argc, argv, "46Dqsp:h")) != -1;) {
        switch (option) {
        case '4': family = AF_INET; break;
        case '6': family = AF_INET6; break;
        case 'D': periodic = true; break;
        case 'q': quiet = true; break;
        case 's': step = true; break;
        case 'p': port = optarg; break;
        case 'h':
            puts("usage: sntp [-46Dqs] [-p PORT] [SERVER]\n"
                 "Defaults to /etc/time.conf or pool.ntp.org. -s steps UTC. -D repeats.");
            return 0;
        default: return 2;
        }
    }
    if (argc - optind > 1) {
        fputs("usage: sntp [-46Dqs] [-p PORT] [SERVER]\n", stderr);
        return 2;
    }
    tunix_time_settings preferences{};
    if (optind == argc) {
        if (const auto error = tunix::time_config::read_preferences(preferences)) {
            errno = error;
            perror("sntp " TUNIX_TIME_CONFIG);
            return 1;
        }
    }
    const char* server = optind < argc ? argv[optind] : preferences.server;
    do {
        Sample sample;
        const bool received = query(server, port, family, sample);
        if (received && !report(server, sample, step, quiet))
            return 1;
        if (!periodic)
            return received ? 0 : 1;
        // Re-resolve at each interval. Delay failures too, including DNS or
        // interface bring-up failures, so a supervisor can launch this early.
        timespec interval{received ? 1024 : 64, 0};
        while (nanosleep(&interval, &interval))
            if (errno != EINTR) {
                perror("sntp sleep");
                return 1;
            }
    } while (true);
}
