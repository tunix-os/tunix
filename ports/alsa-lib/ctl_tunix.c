// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

/* The ALSA mixer controls the system default routes. Resolve each route
 * again on read and use its exact generation for a subsequent change. */
#include <alsa/asoundlib.h>
#include <alsa/control_external.h>
#include <tunix/audio.h>

struct control {
    unsigned direction;
    int volume;
    const char* name;
};
static const struct control controls[] = {
    {TU_AUDIO_PLAYBACK, 1, "Master Playback Volume"},
    {TU_AUDIO_PLAYBACK, 0, "Master Playback Switch"},
    {TU_AUDIO_CAPTURE, 1, "Capture Volume"},
    {TU_AUDIO_CAPTURE, 0, "Capture Switch"},
};

struct mixer {
    snd_ctl_ext_t ext;
    unsigned present[sizeof(controls) / sizeof(controls[0])], count;
};

static void destroy(snd_ctl_ext_t* ext) {
    free(ext->private_data);
}

static int count(snd_ctl_ext_t* ext) {
    return ((struct mixer*)ext->private_data)->count;
}

static int list(snd_ctl_ext_t* ext, unsigned offset, snd_ctl_elem_id_t* id) {
    struct mixer* m = ext->private_data;
    if (offset >= m->count)
        return -ENOENT;
    snd_ctl_elem_id_set_interface(id, SND_CTL_ELEM_IFACE_MIXER);
    snd_ctl_elem_id_set_name(id, controls[m->present[offset]].name);
    return 0;
}

static snd_ctl_ext_key_t find(snd_ctl_ext_t* ext, const snd_ctl_elem_id_t* id) {
    struct mixer* m = ext->private_data;
    if (snd_ctl_elem_id_get_index(id) != 0)
        return SND_CTL_EXT_KEY_NOT_FOUND;
    for (unsigned i = 0; i < m->count; i++)
        if (!strcmp(controls[m->present[i]].name, snd_ctl_elem_id_get_name(id)))
            return m->present[i];
    return SND_CTL_EXT_KEY_NOT_FOUND;
}

static int attr(snd_ctl_ext_t* ext, snd_ctl_ext_key_t k, int* type, unsigned* access, unsigned* n) {
    (void)ext;
    *n = 1;
    *type = controls[k].volume ? SND_CTL_ELEM_TYPE_INTEGER : SND_CTL_ELEM_TYPE_BOOLEAN;
    *access = SND_CTL_EXT_ACCESS_READWRITE | SND_CTL_EXT_ACCESS_VOLATILE;
    return 0;
}

static int bounds(snd_ctl_ext_t* ext, snd_ctl_ext_key_t k, long* min, long* max, long* step) {
    (void)ext;
    *min = 0;
    *max = controls[k].volume ? 100 : 1;
    *step = 1;
    return 0;
}

static int get_value(snd_ctl_ext_t* ext, snd_ctl_ext_key_t k, long* value) {
    (void)ext;
    struct tunix_audio_device d;
    if (tunix_audio_get_device((struct tunix_audio_endpoint){0}, controls[k].direction, &d))
        return -errno;
    *value = controls[k].volume ? (d.volume + 5000) / 10000 : !(d.flags & TU_AUDIO_MUTED);
    return 0;
}

static int set_value(snd_ctl_ext_t* ext, snd_ctl_ext_key_t k, long* value) {
    (void)ext;
    struct tunix_audio_device d;
    const struct control* c = controls + k;
    if (*value < 0 || *value > (c->volume ? 100 : 1))
        return -EINVAL;
    if (tunix_audio_get_device((struct tunix_audio_endpoint){0}, c->direction, &d))
        return -errno;
    const unsigned setting = c->volume ? TU_AUDIO_VOLUME : TU_AUDIO_MUTE;
    const unsigned target = c->volume ? *value * 10000 : !*value;
    if (target == (c->volume ? d.volume : !!(d.flags & TU_AUDIO_MUTED)))
        return 0;
    return tunix_audio_set(d.endpoint, c->direction, setting, target) ? -errno : 1;
}

static const snd_ctl_ext_callback_t callbacks = {
    .close = destroy,
    .elem_count = count,
    .elem_list = list,
    .find_elem = find,
    .get_attribute = attr,
    .get_integer_info = bounds,
    .read_integer = get_value,
    .write_integer = set_value,
};

SND_CTL_PLUGIN_DEFINE_FUNC(tunix) {
    (void)root;
    (void)conf;
    struct mixer* m = calloc(1, sizeof(*m));
    if (!m)
        return -ENOMEM;
    m->ext = (snd_ctl_ext_t){.version = SND_CTL_EXT_VERSION,
                             .card_idx = -1,
                             .id = "Tunix",
                             .name = "Tunix audio",
                             .longname = "Tunix audio default routes",
                             .driver = "tunix",
                             .mixername = "Tunix Mixer",
                             .poll_fd = -1,
                             .callback = &callbacks,
                             .private_data = m};
    for (unsigned i = 0; i < sizeof(controls) / sizeof(controls[0]); i += 2) {
        struct tunix_audio_device d;
        if (!tunix_audio_get_device((struct tunix_audio_endpoint){0}, controls[i].direction, &d)) {
            m->present[m->count++] = i;
            m->present[m->count++] = i + 1;
        }
    }
    int err = m->count ? snd_ctl_ext_create(&m->ext, name, mode) : -ENODEV;
    if (err < 0)
        free(m);
    else
        *handlep = m->ext.handle;
    return err;
}

SND_CTL_PLUGIN_SYMBOL(tunix)
