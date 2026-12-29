// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "audioctl.hpp"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <signal.h>
#include <string.h>
#include <unistd.h>

namespace {
// RIFF chunks are little-endian and padded to two-byte boundaries. Read the
// prefix we understand and skip unknown metadata without allocating its size.
struct Chunk {
    char tag[4];
    uint32_t bytes;
};

struct Pcm {
    uint16_t type, channels;
    uint32_t rate, bytes;
    uint16_t align, bits;
};

struct Wave {
    Chunk riff;
    char type[4];
    Chunk format;
    Pcm pcm;
    Chunk data;
};

static_assert(sizeof(Wave) == 44);

Wave header(uint32_t frames) {
    return {{{'R', 'I', 'F', 'F'}, 36 + 4 * frames},
            {'W', 'A', 'V', 'E'},
            {{'f', 'm', 't', ' '}, 16},
            {1, 2, 48000, 192000, 4, 16},
            {{'d', 'a', 't', 'a'}, 4 * frames}};
}

volatile sig_atomic_t interrupted = 0;

void interrupt(int) {
    interrupted = 1;
}

struct Session {
    int fd = -1;
    tunix_audio_stream* stream{};
    bool partial{};
    uint32_t written{};

    ~Session() {
        tunix_audio_close(stream);
        // A revoked or interrupted recording still contains valid PCM. An
        // exclusive regular file can be shortened to the last whole block.
        // An output pipe is never seekable and must keep its original header.
        if (partial) {
            const auto h = header(written);
            if (pwrite(fd, &h, sizeof(h), 0) != ssize_t(sizeof(h)) ||
                ftruncate(fd, off_t(sizeof(h)) + 4 * off_t(written)))
                perror("audiorecord: finalize partial recording");
        }
        if (fd >= 0)
            close(fd);
    }

    bool read_all(void* data, size_t n) {
        auto* p = static_cast<char*>(data);
        while (n) {
            const auto result = read(fd, p, n);
            if (!result)
                errno = EIO;
            if (result < 0 && errno == EINTR)
                continue;
            if (result <= 0)
                return false;
            p += result;
            n -= size_t(result);
        }
        return true;
    }

    bool write_all(const void* data, size_t n) {
        auto* p = static_cast<const char*>(data);
        while (n) {
            const auto result = write(fd, p, n);
            if (result < 0 && errno == EINTR)
                continue;
            if (result <= 0)
                return false;
            p += result;
            n -= size_t(result);
        }
        return true;
    }

    bool parse(tunix_audio_format& format, uint32_t& frames) {
        Chunk file;
        char type[4];
        if (!read_all(&file, sizeof(file)) || memcmp(file.tag, "RIFF", 4) || file.bytes < 4 ||
            !read_all(type, 4) || memcmp(type, "WAVE", 4))
            return false;
        uint32_t remain = file.bytes - 4;
        uint32_t stride = 0;
        while (remain >= sizeof(Chunk)) {
            Chunk chunk;
            if (!read_all(&chunk, sizeof(chunk)))
                return false;
            remain -= sizeof(chunk);
            if (chunk.bytes > remain)
                return false;
            auto skip = chunk.bytes + (chunk.bytes & 1);
            if (!memcmp(chunk.tag, "fmt ", 4)) {
                Pcm pcm{};
                if (stride || chunk.bytes < sizeof(pcm) || !read_all(&pcm, sizeof(pcm)))
                    return false;
                skip -= sizeof(pcm);
                format = {pcm.rate, pcm.channels, 0, 0};
                if (pcm.type == 0xfffe) {
                    // WAVE_FORMAT_EXTENSIBLE. Valid bits are left-aligned in
                    // integer containers. Only admit PCM and IEEE float GUIDs.
                    struct Extension {
                        uint16_t bytes, valid;
                        uint32_t speakers, subtype;
                        uint8_t suffix[12];
                    } extra{};

                    constexpr uint8_t guid[] = {0, 0,    0x10, 0,    0x80, 0,
                                                0, 0xaa, 0,    0x38, 0x9b, 0x71};
                    static_assert(sizeof(extra) == 24);
                    if (chunk.bytes < sizeof(pcm) + sizeof(extra) ||
                        !read_all(&extra, sizeof(extra)) || extra.bytes < 22 ||
                        extra.bytes > chunk.bytes - sizeof(pcm) - 2 ||
                        memcmp(extra.suffix, guid, sizeof(guid)) ||
                        (extra.subtype != 1 && extra.subtype != 3) || !extra.valid ||
                        extra.valid > pcm.bits || (extra.subtype == 3 && extra.valid != pcm.bits))
                        return false;
                    skip -= sizeof(extra);
                    format.channel_mask = extra.speakers;
                    pcm.type = uint16_t(extra.subtype);
                }
                if (pcm.type == 1) {
                    switch (pcm.bits) {
                    case 8:
                        format.encoding = TU_AUDIO_U8;
                        break;
                    case 16:
                        format.encoding = TU_AUDIO_S16;
                        break;
                    case 24:
                        format.encoding = TU_AUDIO_S24;
                        break;
                    case 32:
                        format.encoding = TU_AUDIO_S32;
                        break;
                    }
                } else if (pcm.type == 3 && (pcm.bits == 32 || pcm.bits == 64))
                    format.encoding = pcm.bits == 32 ? TU_AUDIO_F32 : TU_AUDIO_F64;
                stride = tunix_audio_frame_bytes(&format);
                if (!stride || stride != pcm.align || uint64_t(stride) * pcm.rate != pcm.bytes)
                    return false;
            } else if (!memcmp(chunk.tag, "data", 4)) {
                if (!stride || chunk.bytes % stride)
                    return false;
                frames = chunk.bytes / stride;
                return true;
            }
            if (skip > remain)
                return false;
            remain -= skip;
            char scratch[1024];
            while (skip) {
                const size_t n = skip > sizeof(scratch) ? sizeof(scratch) : skip;
                if (!read_all(scratch, n))
                    return false;
                skip -= n;
            }
        }
        return false;
    }
};

int error(const char* msg) {
    perror(msg);
    return 1;
}
}

int wave_command(bool record, tunix_audio_endpoint endpoint, const char* path, uint32_t seconds) {
    Session io;
    tunix_audio_config config{};
    config.endpoint = endpoint;
    config.direction = record ? TU_AUDIO_CAPTURE : TU_AUDIO_PLAYBACK;
    strcpy(config.name, record ? "audiorecord" : "audioplay");
    uint32_t left = 0;
    if (record) {
        if (!seconds || seconds > (UINT32_MAX - 36) / (4u * 48000u)) {
            dprintf(2, "audiorecord: duration will not fit a PCM WAVE file\n");
            return 2;
        }
        left = 48000 * seconds;
        config.format = {48000, 2, TU_AUDIO_S16, 3};
    } else {
        io.fd = !strcmp(path, "-") ? dup(0) : open(path, O_RDONLY | O_CLOEXEC);
        if (io.fd < 0)
            return error(path);
        if (!io.parse(config.format, left)) {
            dprintf(2, "audioplay: expected a PCM or float RIFF/WAVE stream\n");
            return 1;
        }
        if (!left)
            return 0;
    }
    if (tunix_audio_open(&config, &io.stream))
        return error("open audio stream");
    const auto stride = tunix_audio_frame_bytes(&config.format);
    bool running = false;
    if (record) {
        // Open only after admission. Never overwrite an existing recording.
        io.fd =
            !strcmp(path, "-") ? dup(1) : open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
        if (io.fd < 0)
            return error(path);
        const Wave hdr = header(left);
        if (!io.write_all(&hdr, sizeof(hdr)))
            return error(path);
        io.partial = strcmp(path, "-") != 0;
        struct sigaction action{};
        action.sa_handler = interrupt;
        if (sigaction(SIGINT, &action, nullptr) || tunix_audio_start(io.stream))
            return error("start recording");
        running = true;
    }
    while (left) {
        if (interrupted) {
            errno = EINTR;
            return error("recording");
        }
        uint32_t frames = left;
        void* data;
        if (tunix_audio_wait(io.stream, 1, UINT64_MAX) ||
            tunix_audio_begin(io.stream, &data, &frames))
            return error("audio transfer");
        const size_t bytes = size_t(frames) * stride;
        if (!(record ? io.write_all(data, bytes) : io.read_all(data, bytes)) ||
            tunix_audio_commit(io.stream, frames))
            return error("WAVE transfer");
        if (!running && tunix_audio_start(io.stream))
            return error("start playback");
        running = true;
        left -= frames;
        io.written += frames;
    }
    io.partial = false;
    if (record ? tunix_audio_pause(io.stream) : tunix_audio_drain(io.stream, UINT64_MAX))
        return error("finish stream");
    tunix_audio_status status{};
    if (tunix_audio_query(io.stream, &status))
        return error("stream status");
    const auto fd = io.fd;
    io.fd = -1;
    if (close(fd))
        return error(path);
    if (status.xruns)
        dprintf(2, "audio: %lu stream discontinuities\n", status.xruns);
    return 0;
}
