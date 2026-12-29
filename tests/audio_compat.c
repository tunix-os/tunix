// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <stdio.h>
#include <stdlib.h>
#include <errno.h>
#include <unistd.h>
#include <signal.h>
#include <poll.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/timerfd.h>
#include <sys/signalfd.h>
#include <grp.h>
#include <stdint.h>
#include <stdbool.h>
#include <jack/jack.h>
#include <stdatomic.h>
#include <tunix/audio.h>
#include <sndfile.h>
#include <string.h>

static int descriptors(void) {
    sigset_t m;
    sigemptyset(&m);
    sigaddset(&m, SIGUSR1);
    if (sigprocmask(SIG_BLOCK, &m, NULL))
        return 1;
    int f = signalfd(-1, &m, SFD_NONBLOCK | SFD_CLOEXEC);
    if (f < 0 || kill(getpid(), SIGUSR1))
        return 2;
    struct pollfd p = {f, POLLIN, 0};
    struct signalfd_siginfo s;
    if (poll(&p, 1, 100) != 1 || read(f, &s, sizeof s) != sizeof s || s.ssi_signo != SIGUSR1)
        return 3;
    close(f);
    sigprocmask(SIG_UNBLOCK, &m, NULL);
    f = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    struct itimerspec value = {{0, 0}, {0, 1500000}};
    if (f < 0 || timerfd_settime(f, 0, &value, NULL) || timerfd_gettime(f, &value))
        return 4;
    uint64_t count;
    p.fd = f;
    if (poll(&p, 1, 100) != 1 || read(f, &count, sizeof count) != sizeof count || count != 1)
        return 5;
    close(f);
    return 0;
}

// Exercise the upstream JACK client and its direct graph callback.
static jack_port_t* ports[2];
static atomic_bool play;
static atomic_uint cursor;

static int process(jack_nframes_t n, void* arg) {
    (void)arg;
    float* l = jack_port_get_buffer(ports[0], n);
    float* r = jack_port_get_buffer(ports[1], n);
    unsigned m = atomic_load(&cursor);
    int running = atomic_load(&play);
    for (unsigned i = 0; i < n; ++i) {
        float v = running && m < 48000 ? ((int)(m++ % 4093) - 2046) * (1.0f / 32768) : 0.f;
        l[i] = v;
        r[i] = -v;
    }
    atomic_store(&cursor, m);
    return 0;
}

static int jack_test(void) {
    jack_status_t status;
    jack_client_t* c = jack_client_open("graph-test", JackNoStartServer, &status);
    if (!c) {
        fprintf(stderr, "jack: failed %d\n", status);
        return 1;
    }
    int failed = 0;
    const char** targets =
        jack_get_ports(c, NULL, JACK_DEFAULT_AUDIO_TYPE, JackPortIsInput | JackPortIsPhysical);
    if (!targets || !targets[0] || !targets[1]) {
        fprintf(stderr, "jack: missing ports\n");
        failed = 1;
        goto end;
    }
    for (int i = 0; i < 2; ++i) {
        fprintf(stderr, "jack: dest %s\n", targets[i]);
        ports[i] = jack_port_register(c, i ? "right" : "left", JACK_DEFAULT_AUDIO_TYPE,
                                      JackPortIsOutput, 0);
        if (!ports[i]) {
            failed = 1;
            goto end;
        }
    }
    if (jack_set_process_callback(c, process, NULL) || jack_activate(c)) {
        failed = 1;
        goto end;
    }
    for (int i = 0; i < 2; ++i)
        if (jack_connect(c, jack_port_name(ports[i]), targets[i])) {
            failed = 1;
            goto end;
        }
    usleep(100000);
    atomic_store(&play, 1);
    for (int i = 0; i < 250 && atomic_load(&cursor) != 48000; ++i)
        usleep(10000);
    fprintf(stderr, "jack: %u frames\n", atomic_load(&cursor));
    if (atomic_load(&cursor) != 48000)
        failed = 1;
    usleep(100000);
    jack_deactivate(c);
end:
    if (targets)
        jack_free(targets);
    jack_client_close(c);
    return failed;
}

static pid_t spawn(char* path, char* arg, char* more) {
    pid_t c = fork();
    if (!c) {
        char* args[] = {path, arg, more, NULL};
        execv(path, args);
        perror(path);
        _exit(127);
    }
    return c;
}

static int success(pid_t c, const char* name) {
    int status = -1;
    if (c < 1 || waitpid(c, &status, 0) != c || status) {
        fprintf(stderr, "audio-compat: %s status %d\n", name, status);
        return 1;
    }
    return 0;
}

static int command(char* path, char* arg, char* more) {
    return success(spawn(path, arg, more), path);
}

static int capture(void) {
    // Only the separate, synthetic QEMU null-input case has a boot-time
    // system identity. The ordinary client does not inherit a mic grant.
    pid_t mic = spawn("/usr/bin/pw-tunix-microphone", "--share", NULL);
    if (mic < 1)
        return 1;
    if (command("/usr/bin/pw-record", "--sample-count=9600", "/tmp/test.wav")) {
        kill(mic, SIGTERM);
        success(mic, "share");
        return 1;
    }
    if (success(mic, "share"))
        return 1;
    SF_INFO info = {0};
    SNDFILE* file = sf_open("/tmp/test.wav", SFM_READ, &info);
    if (!file)
        return 1;
    dprintf(1, "audio-compat: pw-record frames=%ld channels=%d rate=%d\n", (long)info.frames,
            info.channels, info.samplerate);
    int ok = info.frames == 9600 && info.channels == 2 && info.samplerate == 48000;
    sf_close(file);
    struct tunix_audio_device d;
    if (tunix_audio_get_device((struct tunix_audio_endpoint){0}, TU_AUDIO_CAPTURE, &d) ||
        (d.flags & TU_AUDIO_RUNNING))
        return 1;
    return !ok;
}

// Keep the daemon and its login alive while a sound device is removed.
// The replacement must serve new clients without replaying the old stream.
static int replace_output(void) {
    pid_t client = spawn("/usr/bin/pw-play", "/tmp/detach.wav", NULL);
    if (client < 0)
        return 1;
    struct tunix_audio_device current;
    struct tunix_audio_endpoint original = {0};
    for (int i = 0; i < 500; ++i) {
        if (!tunix_audio_get_device((struct tunix_audio_endpoint){0}, TU_AUDIO_PLAYBACK,
                                    &current) &&
            (current.flags & TU_AUDIO_RUNNING)) {
            original = current.endpoint;
            break;
        }
        usleep(10000);
    }
    if (original.id) {
        usleep(100000);
        dprintf(1, "audio: unplug active interface\n");
    }
    bool removed = false;
    for (int i = 0; original.id && i < 500; ++i) {
        if (tunix_audio_get_device(original, TU_AUDIO_PLAYBACK, &current) && errno == ENODEV) {
            removed = true;
            break;
        }
        usleep(10000);
    }
    bool fresh = false;
    if (removed)
        dprintf(1, "audio: waiting for replacement\n");
    for (int i = 0; removed && i < 500; ++i) {
        if (!tunix_audio_get_device((struct tunix_audio_endpoint){0}, TU_AUDIO_PLAYBACK,
                                    &current)) {
            // Keep the original client around through reconnection. The
            // new endpoint must stay idle until a new client starts.
            usleep(100000);
            fresh = current.endpoint.provider == original.provider &&
                    current.endpoint.id != original.id &&
                    !tunix_audio_get_device(current.endpoint, TU_AUDIO_PLAYBACK, &current) &&
                    !(current.flags & TU_AUDIO_RUNNING);
            break;
        }
        usleep(10000);
    }
    int status;
    if (kill(client, SIGKILL) && errno != ESRCH)
        return 1;
    return waitpid(client, &status, 0) != client || !fresh;
}

static int playback(void) {
    if (!access("/tmp/detach.wav", F_OK) && replace_output())
        return 1;
    if (command("/usr/bin/pw-link", "-i", NULL) || command("/usr/bin/pactl", "info", NULL) ||
        command("/usr/bin/pw-play", "/tmp/diagnostic.wav", NULL) ||
        command("/usr/bin/paplay", "/tmp/diagnostic.wav", NULL) || jack_test())
        return 1;
    return 0;
}

int main(void) {
    int result = descriptors();
    if (result) {
        dprintf(1, "audio-compat: descriptor check %d failed errno=%d\n", result, errno);
        return result;
    }
    bool recording = access("/tmp/capture-test", F_OK) == 0;
    if (!recording && (setgroups(0, NULL) || setgid(1000) || setuid(1000) || getuid() != 1000)) {
        perror("credentials");
        return 7;
    }
    umask(0077);
    if (mkdir("/tmp/graph", 0700) || setenv("PATH", "/usr/bin:/bin", 1) ||
        setenv("HOME", "/tmp/graph", 1) || setenv("XDG_RUNTIME_DIR", "/tmp/graph", 1) ||
        setenv("LANG", "C", 1))
        return 1;
    pid_t server = spawn("/usr/bin/pipewire", NULL, NULL);
    if (server < 1)
        return 1;
    int status;
    for (int i = 0; i < 500; ++i) {
        if (waitpid(server, &status, WNOHANG) == server) {
            dprintf(1, "audio-compat: daemon early exit %d\n", status);
            return 1;
        }
        if (!access("/tmp/graph/pulse/native", F_OK))
            break;
        usleep(10000);
    }
    result = recording ? capture() : playback();
    if (!recording)
        result |= command("/bin/audioctl", "stats", NULL);
    kill(server, SIGTERM);
    result |= success(server, "PipeWire");
    if (!result)
        dprintf(1, "audio-compat: descriptors, graph and shutdown passed uid=%d\n", getuid());
    return result;
}
