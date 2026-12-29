// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "audioctl.hpp"
#include <tunix/audio_control.h>
#include <tunix/driver/audio_link.hpp>
#include <stdio.h>
#include <stdlib.h>

using namespace tunix::audio;

int audio_error(const char* operation) {
    dprintf(2, "audioctl: %s: %s (%d)\n", operation, strerror(errno), errno);
    return 1;
}

static int inventory() {
    tunix_audio_device device{};
    tunix_audio_endpoint cursor{};
    while (!tunix_audio_next(&cursor, &device))
        printf("%llu:%llu %s%s %s %u Hz %uch period=%u capacity=%u volume=%u%%%s\n",
               (unsigned long long)cursor.provider, (unsigned long long)cursor.id,
               device.direction == TU_AUDIO_CAPTURE ? "input" : "output",
               device.flags & TU_AUDIO_DEFAULT ? "*" : "", device.name, device.format.rate,
               device.format.channels, device.period, device.capacity, device.volume / 10000,
               device.flags & TU_AUDIO_MUTED ? " muted" : "");
    return errno == ENOENT ? 0 : audio_error("device enumeration");
}

int audio_stats(tunix_audio_endpoint endpoint, uint32_t direction) {
    Link link;
    tunix_audio_request message{TU_AUDIO_PROTOCOL, TU_AUDIO_STATS, {}, 0};
    message.config.endpoint = endpoint;
    message.config.direction = direction;
    tunix_audio_reply reply{};
    if (auto e = request(link, message, reply)) {
        errno = e;
        return audio_error("statistics");
    }
    const auto& s = reply.metrics;
    printf("audio: streams=%u cycles=%lu frames=%lu late=%lu underruns=%lu overruns=%lu "
           "max_late_ns=%lu max_busy_ns=%lu busy_ns=%lu hardware_xruns=%lu "
           "hardware_frames=%lu hardware_ns=%lu target=%u\n",
           s.streams, s.cycles, s.frames, s.late, s.underruns, s.overruns, s.max_late_ns,
           s.max_busy_ns, s.busy_ns, s.driver_xruns, s.driver_position, s.driver_time_ns, s.target);
    return 0;
}

namespace {
int usage() {
    dprintf(
        2,
        "usage: audioctl [-i] [-d PROVIDER:ID] [list|stats|default|volume 0..100|mute on|off|toggle|louder|quieter|revoke]\n"
        "       audioplay [-d PROVIDER:ID] FILE.wav\n"
        "       audiorecord [-d PROVIDER:ID] [-t SECONDS] FILE.wav\n");
    return 2;
}

bool number(const char* text, uint64_t limit, uint64_t& value) {
    if (!text[0] || *text < '0' || *text > '9')
        return false;
    char* end;
    errno = 0;
    value = strtoull(text, &end, 10);
    return !*end && !errno && value <= limit;
}
}

extern "C" int main(int argc, char** argv) {
    const char* name = strrchr(argv[0], '/');
    name = name ? name + 1 : argv[0];
    const bool record = !strcmp(name, "audiorecord");
    const bool play = !strcmp(name, "audioplay");
    unsigned direction = record ? TU_AUDIO_CAPTURE : TU_AUDIO_PLAYBACK;
    tunix_audio_endpoint endpoint{};
    uint64_t seconds = 10;
    int i = 1;
    for (; i < argc; ++i) {
        if (!strcmp(argv[i], "-i") && !record && !play)
            direction = TU_AUDIO_CAPTURE;
        else if (!strcmp(argv[i], "-t") && record && i + 1 < argc) {
            if (!number(argv[++i], UINT32_MAX, seconds))
                return usage();
        } else if (!strcmp(argv[i], "-d") && i + 1 < argc) {
            char* id = strchr(argv[++i], ':');
            if (!id)
                return usage();
            *id++ = 0;
            if (!number(argv[i], UINT64_MAX, endpoint.provider) || !endpoint.provider ||
                !number(id, UINT64_MAX - 1, endpoint.id) || !endpoint.id)
                return usage();
        } else
            break;
    }
    if (record || play)
        return i + 1 == argc ? wave_command(record, endpoint, argv[i], seconds) : usage();
    if (i == argc)
        return inventory();
    auto* verb = argv[i++];
    if (i == argc && !strcmp(verb, "list"))
        return inventory();
#if TUNIX_AUDIO_TEST
    if (i + 1 == argc && !strcmp(verb, "test"))
        return audio_qualify(argv[i]);
#endif
    if (i == argc && !strcmp(verb, "stats"))
        return audio_stats(endpoint, direction);
    uint32_t op;
    uint64_t value = 0;
    if (i == argc && !strcmp(verb, "default") && endpoint.id)
        op = TU_AUDIO_DEFAULT_ROUTE;
    else if (i == argc && !strcmp(verb, "revoke"))
        op = TU_AUDIO_STOP_RECORDINGS;
    else if (i == argc && (!strcmp(verb, "louder") || !strcmp(verb, "quieter"))) {
        op = !strcmp(verb, "louder") ? TU_AUDIO_RAISE : TU_AUDIO_LOWER;
        value = 50000;
    } else if (i + 1 == argc && !strcmp(verb, "mute") && !strcmp(argv[i], "toggle"))
        op = TU_AUDIO_TOGGLE_MUTE;
    else if (i + 1 == argc && !strcmp(verb, "volume") && number(argv[i], 100, value)) {
        value *= 10000;
        op = TU_AUDIO_VOLUME;
    } else if (i + 1 == argc && !strcmp(verb, "mute") &&
               (!strcmp(argv[i], "on") || !strcmp(argv[i], "off"))) {
        value = !strcmp(argv[i], "on");
        op = TU_AUDIO_MUTE;
    } else
        return usage();
    return tunix_audio_set(endpoint, direction, op, value) ? audio_error(verb) : 0;
}
