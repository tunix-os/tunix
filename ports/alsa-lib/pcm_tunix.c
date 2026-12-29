// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

/* Native shared PCM transport for ALSA. The ioplug owns ALSA's logical
 * pointers. Only the Tunix queue and audio-srv's device clock retire frames.
 */
#include <alsa/asoundlib.h>
#include <alsa/pcm_external.h>
#include <limits.h>
#include <tunix/audio.h>

struct tunix_pcm {
    snd_pcm_ioplug_t io;
    struct tunix_audio_device device;
    struct tunix_audio_stream* stream;
    unsigned width;
    uint32_t threshold;
    uint64_t base, boundary, xruns;
    int running, polling;
};

static int encoding(snd_pcm_format_t format) {
    switch (format) {
    case SND_PCM_FORMAT_U8:
        return TU_AUDIO_U8;
    case SND_PCM_FORMAT_S16_LE:
        return TU_AUDIO_S16;
    case SND_PCM_FORMAT_S24_3LE:
        return TU_AUDIO_S24;
    case SND_PCM_FORMAT_S24_LE:
        return TU_AUDIO_S24_32;
    case SND_PCM_FORMAT_S32_LE:
        return TU_AUDIO_S32;
    case SND_PCM_FORMAT_FLOAT_LE:
        return TU_AUDIO_F32;
    case SND_PCM_FORMAT_FLOAT64_LE:
        return TU_AUDIO_F64;
    default:
        return 0;
    }
}

static int release_stream(snd_pcm_ioplug_t* io) {
    struct tunix_pcm* p = io->private_data;
    tunix_audio_close(p->stream);
    p->stream = NULL;
    p->polling = p->running = 0;
    return 0;
}

static int close_pcm(snd_pcm_ioplug_t* io) {
    release_stream(io);
    free(io->private_data);
    return 0;
}

static int params(snd_pcm_ioplug_t* io, snd_pcm_hw_params_t* hw) {
    (void)hw;
    struct tunix_pcm* p = io->private_data;
    if (!io->period_size || !io->buffer_size || io->buffer_size > UINT32_MAX)
        return -EINVAL;
    release_stream(io);
    struct tunix_audio_config config = {
        .endpoint = p->device.endpoint,
        .direction = p->device.direction,
        .format = {io->rate, io->channels, encoding(io->format), 0},
        .period = io->period_size,
        .capacity = io->buffer_size,
        .name = "ALSA",
    };
    p->width = tunix_audio_frame_bytes(&config.format);
    p->threshold = config.period;
    return tunix_audio_open(&config, &p->stream) ? -errno : 0;
}

static int set_sw(snd_pcm_ioplug_t* io, snd_pcm_sw_params_t* sw) {
    struct tunix_pcm* p = io->private_data;
    snd_pcm_uframes_t threshold, boundary;
    if (snd_pcm_sw_params_get_avail_min(sw, &threshold) < 0 ||
        snd_pcm_sw_params_get_boundary(sw, &boundary) < 0 || !boundary)
        return -EINVAL;
    p->boundary = boundary;
    p->threshold = threshold > io->buffer_size ? io->buffer_size : (threshold ? threshold : 1);
    if (p->polling && tunix_audio_poll_fd(p->stream, p->threshold) < 0)
        return -errno;
    return 0;
}

static int start(snd_pcm_ioplug_t* io) {
    struct tunix_pcm* p = io->private_data;
    if (tunix_audio_start(p->stream))
        return -errno;
    p->running = 1;
    return 0;
}

static int pause_pcm(snd_pcm_ioplug_t* io, int enable) {
    struct tunix_pcm* p = io->private_data;
    if (!enable)
        return start(io);
    if (tunix_audio_pause(p->stream))
        return -errno;
    p->running = 0;
    return 0;
}

static int prepare(snd_pcm_ioplug_t* io) {
    struct tunix_pcm* p = io->private_data;
    struct tunix_audio_status status;
    if (tunix_audio_flush(p->stream) || tunix_audio_query(p->stream, &status))
        return -errno;
    p->running = 0;
    p->base = status.position;
    p->xruns = status.xruns;
    return 0;
}

static int stop(snd_pcm_ioplug_t* io) {
    struct tunix_pcm* p = io->private_data;
    p->running = 0;
    return p->stream && tunix_audio_flush(p->stream) ? -errno : 0;
}

static int drain(snd_pcm_ioplug_t* io) {
    struct tunix_pcm* p = io->private_data;
    struct tunix_audio_status status;
    if (io->stream == SND_PCM_STREAM_CAPTURE)
        return 0;
    if (tunix_audio_query(p->stream, &status))
        return -errno;
    if (status.available == io->buffer_size && !p->running)
        return 0;
    int err = p->running ? 0 : start(io);
    if (err < 0)
        return err;
    if (io->nonblock && status.available < io->buffer_size)
        return -EAGAIN;
    if (tunix_audio_drain(p->stream, UINT64_MAX))
        return -errno;
    p->running = 0;
    return 0;
}

static snd_pcm_sframes_t pointer(snd_pcm_ioplug_t* io) {
    struct tunix_pcm* p = io->private_data;
    struct tunix_audio_status status;
    if (tunix_audio_query(p->stream, &status))
        return errno == EAGAIN ? (snd_pcm_sframes_t)io->hw_ptr : -errno;
    if (p->running && status.xruns != p->xruns && io->state != SND_PCM_STATE_DRAINING)
        return -EPIPE;
    // ALSA's logical boundary lets the caller sleep through a full ring
    // without confusing N retired frames with an empty, motionless ring.
    return (status.position - p->base) % (p->boundary ? p->boundary : io->buffer_size);
}

static int delay(snd_pcm_ioplug_t* io, snd_pcm_sframes_t* delayp) {
    struct tunix_pcm* p = io->private_data;
    struct tunix_audio_status status;
    if (tunix_audio_query(p->stream, &status))
        return -errno;
    *delayp = status.delay;
    return 0;
}

static snd_pcm_sframes_t transfer(snd_pcm_ioplug_t* io, const snd_pcm_channel_area_t* areas,
                                  snd_pcm_uframes_t offset, snd_pcm_uframes_t size) {
    struct tunix_pcm* p = io->private_data;
    if (areas[0].first % 8 || areas[0].step != p->width * 8 || size > io->buffer_size)
        return -EINVAL;
    unsigned char* samples = (unsigned char*)areas[0].addr + areas[0].first / 8 + offset * p->width;
    snd_pcm_sframes_t copied = 0;
    while (size) {
        void* data;
        uint32_t n = size;
        if (tunix_audio_begin(p->stream, &data, &n))
            return copied ? copied : -errno;
        size_t bytes = (size_t)n * p->width;
        if (io->stream == SND_PCM_STREAM_CAPTURE)
            memcpy(samples, data, bytes);
        else
            memcpy(data, samples, bytes);
        if (tunix_audio_commit(p->stream, n))
            return copied ? copied : -errno;
        samples += bytes;
        copied += n;
        size -= n;
    }
    return copied;
}

static int descriptors(snd_pcm_ioplug_t* io, struct pollfd* fd, unsigned space) {
    struct tunix_pcm* p = io->private_data;
    if (!space || !fd)
        return 0;
    int socket = tunix_audio_poll_fd(p->stream, p->threshold);
    if (socket < 0)
        return -errno;
    p->polling = 1;
    *fd = (struct pollfd){socket, POLLIN, 0};
    return 1;
}

static int ready(snd_pcm_ioplug_t* io, struct pollfd* fd, unsigned count, unsigned short* result) {
    struct tunix_pcm* p = io->private_data;
    struct tunix_audio_status status;
    if (count != 1 || !fd)
        return -EINVAL;
    *result = fd->revents & (POLLERR | POLLHUP | POLLNVAL);
    if (!*result && (fd->revents & POLLIN)) {
        if (tunix_audio_poll_fd(p->stream, p->threshold) < 0 ||
            tunix_audio_query(p->stream, &status))
            return -errno;
        if (status.available >= p->threshold)
            *result = io->stream == SND_PCM_STREAM_PLAYBACK ? POLLOUT : POLLIN;
    }
    return 0;
}

static const snd_pcm_ioplug_callback_t callbacks = {
    .start = start,
    .stop = stop,
    .pointer = pointer,
    .transfer = transfer,
    .hw_params = params,
    .hw_free = release_stream,
    .sw_params = set_sw,
    .prepare = prepare,
    .pause = pause_pcm,
    .drain = drain,
    .delay = delay,
    .close = close_pcm,
    .poll_descriptors = descriptors,
    .poll_revents = ready,
};

SND_PCM_PLUGIN_DEFINE_FUNC(tunix) {
    (void)root;
    (void)conf;
    struct tunix_pcm* p = calloc(1, sizeof(*p));
    if (!p)
        return -ENOMEM;
    const unsigned direction =
        stream == SND_PCM_STREAM_CAPTURE ? TU_AUDIO_CAPTURE : TU_AUDIO_PLAYBACK;
    if (tunix_audio_get_device((struct tunix_audio_endpoint){0}, direction, &p->device)) {
        int error = errno;
        free(p);
        return -error;
    }
    p->io = (snd_pcm_ioplug_t){
        .version = SND_PCM_IOPLUG_VERSION,
        .name = "Tunix audio",
        .flags = SND_PCM_IOPLUG_FLAG_MONOTONIC | SND_PCM_IOPLUG_FLAG_BOUNDARY_WA,
        .poll_fd = -1,
        .callback = &callbacks,
        .private_data = p,
    };
    int err = snd_pcm_ioplug_create(&p->io, name, stream, mode);
    if (err < 0) {
        free(p);
        return err;
    }
    static const unsigned formats[] = {SND_PCM_FORMAT_S16_LE,   SND_PCM_FORMAT_S32_LE,
                                       SND_PCM_FORMAT_S24_3LE,  SND_PCM_FORMAT_S24_LE,
                                       SND_PCM_FORMAT_FLOAT_LE, SND_PCM_FORMAT_FLOAT64_LE,
                                       SND_PCM_FORMAT_U8};
    static const unsigned access[] = {SND_PCM_ACCESS_RW_INTERLEAVED};
    unsigned channels = p->device.format.channels;
    if ((err = snd_pcm_ioplug_set_param_list(&p->io, SND_PCM_IOPLUG_HW_ACCESS, 1, access)) < 0 ||
        (err = snd_pcm_ioplug_set_param_list(&p->io, SND_PCM_IOPLUG_HW_FORMAT,
                                             sizeof(formats) / sizeof(formats[0]), formats)) < 0 ||
        (err = snd_pcm_ioplug_set_param_minmax(&p->io, SND_PCM_IOPLUG_HW_CHANNELS,
                                               channels <= 2 ? 1 : channels,
                                               channels <= 2 ? 2 : channels)) < 0 ||
        (err = snd_pcm_ioplug_set_param_minmax(&p->io, SND_PCM_IOPLUG_HW_RATE, 1, INT_MAX)) < 0 ||
        (err = snd_pcm_ioplug_set_param_minmax(&p->io, SND_PCM_IOPLUG_HW_PERIOD_BYTES, 1,
                                               INT_MAX)) < 0 ||
        (err = snd_pcm_ioplug_set_param_minmax(&p->io, SND_PCM_IOPLUG_HW_BUFFER_BYTES, 2,
                                               INT_MAX)) < 0 ||
        (err = snd_pcm_ioplug_set_param_minmax(&p->io, SND_PCM_IOPLUG_HW_PERIODS, 2, INT_MAX)) <
            0) {
        snd_pcm_ioplug_delete(&p->io);
        return err;
    }
    *pcmp = p->io.pcm;
    return 0;
}

SND_PCM_PLUGIN_SYMBOL(tunix)
