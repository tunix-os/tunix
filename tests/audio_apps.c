// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

/* A real port (SDL_mixer) supplies the audio callback, including its ordinary
 * startup, silence padding and shutdown. The host checks every non-silent frame. */
#include <SDL.h>
#include <SDL_mixer.h>
#include <alsa/asoundlib.h>
#include <poll.h>
#include <sys/wait.h>
#include <stdio.h>
#include <unistd.h>
#include <tunix/audio_control.h>
#include <string.h>

static SDL_atomic_t produced;

static void fill(void* context, Uint8* samples, int bytes) {
    (void)context;
    int16_t* pcm = (int16_t*)samples;
    int cursor = SDL_AtomicGet(&produced);
    for (int i = 0; i < bytes / 4 && cursor < 48000; i++, cursor++) {
        pcm[2 * i] = cursor % 4093 - 2046;
        pcm[2 * i + 1] = -pcm[2 * i];
    }
    SDL_AtomicSet(&produced, cursor);
}

static int play_sdl(void) {
    if (SDL_Init(SDL_INIT_AUDIO | SDL_INIT_TIMER) < 0 ||
        Mix_OpenAudio(48000, AUDIO_S16SYS, 2, 512) < 0) {
        fprintf(stderr, "SDL_mixer: %s\n", SDL_GetError());
        return 1;
    }
    const char* name = SDL_GetCurrentAudioDriver();
    if (!name || strcmp(name, "tunix") || SDL_GetNumAudioDevices(0) <= 0)
        return 2;
    printf("SDL2: %s, %s\n", name, SDL_GetAudioDeviceName(0, 0));
    Mix_SetPostMix(fill, NULL);
    for (int i = 0; SDL_AtomicGet(&produced) < 48000 && i < 500; ++i)
        SDL_Delay(10);
    SDL_Delay(150);
    Mix_CloseAudio();
    SDL_Quit();
    return SDL_AtomicGet(&produced) != 48000;
}

#define CHECK(e)                                                                                   \
    do {                                                                                           \
        int rc = (e);                                                                              \
        if (rc < 0) {                                                                              \
            fprintf(stderr, "%s: %s (%d)\n", #e, snd_strerror(rc), rc);                            \
            return 1;                                                                              \
        }                                                                                          \
    } while (0)

static int play_alsa(void) {
    snd_ctl_t* ctl;
    snd_ctl_elem_list_t* controls;
    snd_ctl_elem_list_alloca(&controls);
    CHECK(snd_ctl_open(&ctl, "default", 0));
    CHECK(snd_ctl_elem_list(ctl, controls));
    unsigned n = snd_ctl_elem_list_get_count(controls);
    printf("ALSA: %u mixer controls\n", n);
    if (n < 2)
        return 1;
    CHECK(snd_ctl_close(ctl));

    snd_pcm_t* pcm;
    CHECK(snd_pcm_open(&pcm, "default", SND_PCM_STREAM_PLAYBACK, 0));
    CHECK(snd_pcm_set_params(pcm, SND_PCM_FORMAT_S16_LE, SND_PCM_ACCESS_RW_INTERLEAVED, 2, 48000, 0,
                             50000));
    // Our writes intentionally straddle period and ring boundaries. Start
    // with a full period queued; waiting for an entire ring can deadlock if
    // the last partial write leaves less than avail_min free before start.
    snd_pcm_sw_params_t* sw;
    snd_pcm_sw_params_alloca(&sw);
    snd_pcm_uframes_t threshold;
    CHECK(snd_pcm_sw_params_current(pcm, sw));
    CHECK(snd_pcm_sw_params_get_avail_min(sw, &threshold));
    CHECK(snd_pcm_sw_params_set_start_threshold(pcm, sw, threshold));
    CHECK(snd_pcm_sw_params(pcm, sw));
    struct pollfd fd;
    int nfds = snd_pcm_poll_descriptors(pcm, &fd, 1);
    printf("ALSA poll descriptors=%d\n", nfds);
    if (nfds != 1)
        return 2;
    int16_t data[2 * 500];
    for (int pos = 0; pos < 48000;) {
        if (poll(&fd, 1, 2000) != 1) {
            fprintf(stderr, "poll: expired at frame %d, state %d\n", pos, snd_pcm_state(pcm));
            return 3;
        }
        unsigned short events;
        CHECK(snd_pcm_poll_descriptors_revents(pcm, &fd, 1, &events));
        if (events & (POLLERR | POLLNVAL | POLLHUP))
            return 4;
        if (!(events & POLLOUT))
            continue;
        for (int i = 0; i < 500; ++i) {
            data[2 * i] = (i + pos) % 4093 - 2046;
            data[2 * i + 1] = -data[2 * i];
        }
        int written = snd_pcm_writei(pcm, data, 500);
        CHECK(written);
        if (!written)
            return 5;
        pos += written;
    }
    CHECK(snd_pcm_drain(pcm));
    CHECK(snd_pcm_close(pcm));
    printf("ALSA: poll, writei, drain passed\n");
    usleep(200000);
    return 0;
}

static int invoke(const char* tool, char** args) {
    pid_t child = fork();
    if (child == 0) {
        execv(tool, args);
        perror(tool);
        _exit(127);
    }
    int status;
    if (child < 0 || waitpid(child, &status, 0) != child || !WIFEXITED(status) ||
        WEXITSTATUS(status)) {
        fprintf(stderr, "failed to run %s\n", tool);
        return 1;
    }
    return 0;
}

int main(void) {
    if (play_sdl())
        return 1;
    if (play_alsa())
        return 1;
    int watch = tunix_audio_watch();
    if (watch < 0 || tunix_audio_changed(watch) != 0 ||
        invoke("/usr/bin/amixer", (char*[]){"amixer", "-q", "sset", "Master", "80%", NULL}) ||
        invoke("/usr/bin/amixer", (char*[]){"amixer", "-q", "sset", "Master", "100%", NULL}) ||
        tunix_audio_changed(watch) != 1 || close(watch) ||
        invoke("/usr/bin/aplay", (char*[]){"aplay", "/tmp/diagnostic.wav", NULL}))
        return 1;
    usleep(200000);
    invoke("/bin/audioctl", (char*[]){"audioctl", "stats", NULL});
    if (invoke("/bin/audioplay", (char*[]){"audioplay", "/tmp/surround.wav", NULL}))
        return 1;
    usleep(200000);
    invoke("/bin/audioctl", (char*[]){"audioctl", "stats", NULL});
    if (!access("/tmp/capture-test", F_OK) &&
        (invoke("/usr/bin/arecord", (char*[]){"arecord", "-d", "1", "-r", "48000", "-c", "2", "-f",
                                              "S16_LE", "/tmp/alsa.wav", NULL}) ||
         invoke("/bin/audiorecord", (char*[]){"audiorecord", "-t", "1", "/tmp/native.wav", NULL})))
        return 1;
    return 0;
}
