// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// Native cubeb output. Web content has TU_ALLOW_PLAYBACK only. This backend
// cannot open a microphone, change a device setting or map a hardware buffer.
#include "cubeb-internal.h"
#include <errno.h>
#include <stdbool.h>
#include <pthread.h>
#include <sched.h>
#include <stdlib.h>
#include <time.h>
// Mozilla builds libxul with hidden default visibility. These references
// must bind to the system audio DSO, including during a distribution build.
#pragma GCC visibility push(default)
#include <tunix/audio.h>
#pragma GCC visibility pop

struct endpoint {
  struct tunix_audio_endpoint key;
  struct endpoint* next;
  char id[48];
};

// cubeb requires these prefix fields at stable offsets. Device handles stay
// valid until context destruction, including across collection destruction.
struct cubeb {
  struct cubeb_ops* ops;
  pthread_mutex_t lock;
  struct endpoint* devices;
};
struct cubeb_stream {
  cubeb* context;
  void* user_ptr;
  cubeb_data_callback data;
  cubeb_state_callback state;
  struct tunix_audio_stream* pcm;
  pthread_t thread;
  uint32_t period, gain, delay;
  uint64_t position;
  bool joinable, stop, paused;
};

int tunix_init(cubeb** context, char const* name);

static char const* backend(cubeb* c) { return "tunix"; }

static int preferred(cubeb* c, uint32_t* rate) {
  struct tunix_audio_device device;
  if (tunix_audio_get_device((struct tunix_audio_endpoint){0}, TU_AUDIO_PLAYBACK, &device))
    return CUBEB_ERROR_DEVICE_UNAVAILABLE;
  *rate = device.format.rate;
  return CUBEB_OK;
}

static int channels(cubeb* c, uint32_t* count) {
  struct tunix_audio_device device;
  if (tunix_audio_get_device((struct tunix_audio_endpoint){0}, TU_AUDIO_PLAYBACK, &device))
    return CUBEB_ERROR_DEVICE_UNAVAILABLE;
  *count = device.format.channels;
  return CUBEB_OK;
}

static int minimum(cubeb* c, cubeb_stream_params params, uint32_t* frames) {
  struct tunix_audio_device device;
  if (tunix_audio_get_device((struct tunix_audio_endpoint){0}, TU_AUDIO_PLAYBACK, &device))
    return CUBEB_ERROR_DEVICE_UNAVAILABLE;
  *frames = ((uint64_t)device.period * params.rate * 2 + device.format.rate - 1) /
            device.format.rate;
  return CUBEB_OK;
}

static struct endpoint* intern(cubeb* c, struct tunix_audio_endpoint key) {
  pthread_mutex_lock(&c->lock);
  struct endpoint* p = c->devices;
  while (p && (p->key.provider != key.provider || p->key.id != key.id))
    p = p->next;
  if (!p) {
    p = calloc(1, sizeof *p);
    if (p) {
      p->key = key;
      snprintf(p->id, sizeof p->id, "%llu:%llu", (unsigned long long)key.provider,
               (unsigned long long)key.id);
      p->next = c->devices;
      c->devices = p;
    }
  }
  pthread_mutex_unlock(&c->lock);
  return p;
}

static int release_devices(cubeb* c, cubeb_device_collection* result) {
  for (size_t i = 0; i < result->count; i++)
    free((void*)result->device[i].friendly_name);
  free(result->device);
  result->device = NULL;
  result->count = 0;
  return CUBEB_OK;
}

static int enumerate(cubeb* c, cubeb_device_type type, cubeb_device_collection* result) {
  *result = (cubeb_device_collection){0};
  if (!(type & CUBEB_DEVICE_TYPE_OUTPUT))
    return CUBEB_OK;
  struct tunix_audio_endpoint cursor = {0};
  struct tunix_audio_device device;
  while (!tunix_audio_next(&cursor, &device)) {
    if (device.direction != TU_AUDIO_PLAYBACK)
      continue;
    struct endpoint* key = intern(c, cursor);
    if (!key)
      goto error;
    cubeb_device_info* devices = reallocarray(result->device, result->count + 1, sizeof *devices);
    if (!devices)
      goto error;
    result->device = devices;
    char* name = strdup(device.name);
    if (!name)
      goto error;
    devices[result->count++] = (cubeb_device_info){
      .devid = key, .device_id = key->id, .friendly_name = name, .group_id = key->id,
      .type = CUBEB_DEVICE_TYPE_OUTPUT, .state = CUBEB_DEVICE_STATE_ENABLED,
      .preferred = device.flags & TU_AUDIO_DEFAULT ? CUBEB_DEVICE_PREF_ALL : CUBEB_DEVICE_PREF_NONE,
      .format = CUBEB_DEVICE_FMT_S16NE | CUBEB_DEVICE_FMT_F32NE,
      .default_format = CUBEB_DEVICE_FMT_F32NE,
      .max_channels = device.format.channels, .default_rate = device.format.rate,
      .min_rate = 1000, .max_rate = 384000,
      .latency_lo = device.period, .latency_hi = device.capacity,
    };
  }
  if (errno == ENOENT)
    return CUBEB_OK;
error:
  release_devices(c, result);
  return CUBEB_ERROR;
}

static void release_context(cubeb* c) {
  while (c->devices) {
    struct endpoint* key = c->devices;
    c->devices = key->next;
    free(key);
  }
  pthread_mutex_destroy(&c->lock);
  free(c);
}

static uint64_t clock_ns(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

static void update(cubeb_stream* s) {
  struct tunix_audio_status status;
  if (!tunix_audio_query(s->pcm, &status)) {
    __atomic_store_n(&s->delay, status.delay, __ATOMIC_RELEASE);
    __atomic_store_n(&s->position, status.position, __ATOMIC_RELEASE);
  }
}

// One streaming owner is the only thread touching the borrowed PCM span.
// Lifecycle calls can wake within a bounded wait even on a stalled device.
static void* worker(void* arg) {
  cubeb_stream* s = arg;
  bool running = s->paused;
  s->paused = false;
  tunix_sched_set_latency(TU_LATENCY_INTERACTIVE, 0);
  // Resume before waiting for space. A full paused queue cannot make
  // progress until the device is running again.
  if (running && tunix_audio_start(s->pcm))
    goto failed;
  s->state(s, s->user_ptr, CUBEB_STATE_STARTED);
  while (!__atomic_load_n(&s->stop, __ATOMIC_ACQUIRE)) {
    if (tunix_audio_wait(s->pcm, s->period, clock_ns() + 20000000)) {
      if (errno == ETIMEDOUT || errno == EINTR)
        continue;
      goto failed;
    }
    uint32_t frames = s->period;
    void* buffer;
    if (tunix_audio_begin(s->pcm, &buffer, &frames))
      goto failed;
    long count = s->data(s, s->user_ptr, NULL, buffer, frames);
    if (count < 0 || count > frames) {
      tunix_audio_commit(s->pcm, 0);
      goto failed;
    }
    tunix_audio_volume(s->pcm, __atomic_load_n(&s->gain, __ATOMIC_ACQUIRE));
    if (tunix_audio_commit(s->pcm, count))
      goto failed;
    if (!running && count) {
      if (tunix_audio_start(s->pcm))
        goto failed;
      running = true;
    }
    update(s);
    if (count < frames) {
      if (running && tunix_audio_drain(s->pcm, clock_ns() + 5000000000ULL))
        goto failed;
      update(s);
      s->state(s, s->user_ptr, CUBEB_STATE_DRAINED);
      return NULL;
    }
  }
  if (running && tunix_audio_pause(s->pcm))
    goto failed;
  s->paused = running;
  update(s);
  s->state(s, s->user_ptr, CUBEB_STATE_STOPPED);
  return NULL;
failed:
  s->state(s, s->user_ptr, CUBEB_STATE_ERROR);
  return NULL;
}

static int start(cubeb_stream* s) {
  if (s->joinable)
    return CUBEB_ERROR;
  __atomic_store_n(&s->stop, false, __ATOMIC_RELEASE);
  if (pthread_create(&s->thread, NULL, worker, s))
    return CUBEB_ERROR;
  s->joinable = true;
  return CUBEB_OK;
}

static int stop(cubeb_stream* s) {
  if (s->joinable) {
    __atomic_store_n(&s->stop, true, __ATOMIC_RELEASE);
    if (pthread_join(s->thread, NULL))
      return CUBEB_ERROR;
    s->joinable = false;
  }
  return CUBEB_OK;
}

static void destroy(cubeb_stream* s) {
  if (stop(s) != CUBEB_OK)
    return;
  tunix_audio_close(s->pcm);
  free(s);
}

static int create(cubeb* c, cubeb_stream** stream, char const* name, cubeb_devid input,
                  cubeb_stream_params* in, cubeb_devid output, cubeb_stream_params* out,
                  unsigned latency, cubeb_data_callback data_cb, cubeb_state_callback state_cb,
                  void* user) {
  if (input || in || !out || (out->prefs & CUBEB_STREAM_PREF_LOOPBACK))
    return CUBEB_ERROR_NOT_SUPPORTED;
  unsigned format = out->format == CUBEB_SAMPLE_FLOAT32NE ? TU_AUDIO_F32 :
                    out->format == CUBEB_SAMPLE_S16NE ? TU_AUDIO_S16 : 0;
  if (!format || !out->rate || !out->channels)
    return CUBEB_ERROR_INVALID_FORMAT;
  struct tunix_audio_config request = {
    .direction = TU_AUDIO_PLAYBACK,
    .format = {out->rate, out->channels, format, out->layout},
  };
  if (output) {
    pthread_mutex_lock(&c->lock);
    struct endpoint* p = c->devices;
    while (p && p != output)
      p = p->next;
    if (p)
      request.endpoint = p->key;
    pthread_mutex_unlock(&c->lock);
    if (!p)
      return CUBEB_ERROR_DEVICE_UNAVAILABLE;
  }
  snprintf(request.name, sizeof request.name, "%s", name ? name : "Firefox");
  struct tunix_audio_device dev;
  if (tunix_audio_get_device(request.endpoint, TU_AUDIO_PLAYBACK, &dev))
    return CUBEB_ERROR_DEVICE_UNAVAILABLE;
  request.endpoint = dev.endpoint;
  const uint64_t period = ((uint64_t)dev.period * out->rate + dev.format.rate - 1) /
                          dev.format.rate;
  uint64_t blocks = (latency + period - 1) / period;
  if (blocks < 2)
    blocks = 2;
  if (period > UINT32_MAX / blocks)
    return CUBEB_ERROR_INVALID_PARAMETER;
  request.period = period;
  request.capacity = period * blocks;
  cubeb_stream* s = calloc(1, sizeof *s);
  if (!s)
    return CUBEB_ERROR;
  s->context = c;
  s->user_ptr = user;
  s->data = data_cb;
  s->state = state_cb;
  s->period = request.period;
  s->gain = 1000000;
  if (tunix_audio_open(&request, &s->pcm)) {
    free(s);
    return CUBEB_ERROR_DEVICE_UNAVAILABLE;
  }
  *stream = s;
  return CUBEB_OK;
}

static int position(cubeb_stream* s, uint64_t* frames) {
  *frames = __atomic_load_n(&s->position, __ATOMIC_ACQUIRE);
  return CUBEB_OK;
}
static int latency(cubeb_stream* s, uint32_t* frames) {
  *frames = __atomic_load_n(&s->delay, __ATOMIC_ACQUIRE);
  return CUBEB_OK;
}
static int volume(cubeb_stream* s, float gain) {
  if (!(gain >= 0 && gain <= 1))
    return CUBEB_ERROR_INVALID_PARAMETER;
  __atomic_store_n(&s->gain, (uint32_t)(gain * 1000000), __ATOMIC_RELEASE);
  return CUBEB_OK;
}

static struct cubeb_ops ops = {
  .init = tunix_init, .get_backend_id = backend, .get_max_channel_count = channels,
  .get_min_latency = minimum, .get_preferred_sample_rate = preferred,
  .enumerate_devices = enumerate, .device_collection_destroy = release_devices,
  .destroy = release_context, .stream_init = create, .stream_destroy = destroy,
  .stream_start = start, .stream_stop = stop, .stream_get_position = position,
  .stream_get_latency = latency, .stream_set_volume = volume,
};

int tunix_init(cubeb** context, char const* name) {
  cubeb* c = calloc(1, sizeof *c);
  if (!c)
    return CUBEB_ERROR;
  c->ops = &ops;
  if (pthread_mutex_init(&c->lock, NULL)) {
    free(c);
    return CUBEB_ERROR;
  }
  *context = c;
  return CUBEB_OK;
}
