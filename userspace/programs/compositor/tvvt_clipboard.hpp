// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <wayland-client.h>

#include "primary-client.h"

/**
 * Text exchange on the Wayland thread. A selection source owns an immutable
 * copy. Each outstanding reader holds its own reference and file position.
 * Waiting for an application to read must never stall a PTY or a page flip.
 */
class TerminalClipboard {
    struct Text {
        TerminalClipboard* owner;
        Text* next;
        char* data;
        size_t size, references;
    };

    struct Sender {
        Text* text;
        size_t done;
    };

    static constexpr const char* formats[] = {
        "text/plain;charset=utf-8",
        "text/plain;charset=UTF-8",
        "UTF8_STRING",
        "text/plain",
    };

    template <class T> struct Offer {
        T* handle{};
        const char* format{};

        static void mime(void* data, T* object, const char* type) {
            auto* self = static_cast<Offer*>(data);
            if (object != self->handle)
                return;
            for (const char* candidate : formats) {
                if (candidate == self->format)
                    return;
                if (!strcmp(candidate, type)) {
                    self->format = candidate;
                    return;
                }
            }
        }

        void reset() {
            if (handle)
                destroy(handle);
            *this = {};
        }
    };

    static void destroy(wl_data_offer* offer) {
        wl_data_offer_destroy(offer);
    }

    static void destroy(zwp_primary_selection_offer_v1* offer) {
        zwp_primary_selection_offer_v1_destroy(offer);
    }

    wl_data_device_manager* manager{};
    wl_data_device* device{};
    zwp_primary_selection_device_manager_v1* primary_manager{};
    zwp_primary_selection_device_v1* primary_device{};
    Offer<wl_data_offer> pending, clipboard;
    Offer<zwp_primary_selection_offer_v1> incoming, primary;
    Text* sources{};
    Sender* writers{};
    size_t count{}, capacity{};
    int reader = -1;

    // Two permanent watches (Wayland and PTY), the optional paste reader,
    // then one writable pipe per outstanding delivery. Grow only on send.
    static constexpr size_t base = 3;
    pollfd local[base]{};
    pollfd* polls = local;

    static void release(Text* text) {
        if (!--text->references) {
            free(text->data);
            free(text);
        }
    }

    static void cancelled(Text* text) {
        auto** entry = &text->owner->sources;
        while (*entry != text)
            entry = &(*entry)->next;
        *entry = text->next;
        release(text);
    }

    static void send(Text* text, const char* type, int fd) {
        struct stat st{};
        bool supported = false;
        for (const char* format : formats)
            supported |= !strcmp(type, format);
        // Receiving an fd doesn't establish that it is a transfer pipe.
        if (!supported || fstat(fd, &st) || !S_ISFIFO(st.st_mode) ||
            fcntl(fd, F_SETFL, O_NONBLOCK) || !text->owner->add_writer(text, fd))
            close(fd);
    }

    bool add_writer(Text* text, int fd) {
        if (count == capacity) {
            const size_t next = capacity ? capacity * 2 : 1;
            if (next > SIZE_MAX / sizeof(Sender) || next > SIZE_MAX / sizeof(pollfd) - base)
                return false;
            auto* more = static_cast<Sender*>(realloc(writers, next * sizeof(Sender)));
            if (!more)
                return false;
            writers = more;
            auto* storage = static_cast<pollfd*>(
                realloc(polls == local ? nullptr : polls, (base + next) * sizeof(pollfd)));
            if (!storage)
                return false;
            polls = storage;
            capacity = next;
        }
        ++text->references;
        writers[count] = {text, 0};
        polls[base + count++] = {fd, POLLOUT, 0};
        return true;
    }

    void retire(size_t i) {
        close(polls[base + i].fd);
        release(writers[i].text);
        --count;
        writers[i] = writers[count];
        polls[base + i] = polls[base + count];
    }

public:
    ~TerminalClipboard() {
        while (count)
            retire(count - 1);
        while (sources)
            cancelled(sources);
        stop_reading();
        free(writers);
        if (polls != local)
            free(polls);
    }

    void advertise(wl_registry* registry, uint32_t id, const char* name) {
        if (!strcmp(name, wl_data_device_manager_interface.name))
            manager = static_cast<wl_data_device_manager*>(
                wl_registry_bind(registry, id, &wl_data_device_manager_interface, 1));
        else if (!strcmp(name, zwp_primary_selection_device_manager_v1_interface.name))
            primary_manager =
                static_cast<zwp_primary_selection_device_manager_v1*>(wl_registry_bind(
                    registry, id, &zwp_primary_selection_device_manager_v1_interface, 1));
    }

    bool connect(wl_seat* seat) {
        // Wayland sends the new offer and its formats immediately before
        // selection or drag enter. A terminal accepts text on paste only.
        static const wl_data_offer_listener formats_event{Offer<wl_data_offer>::mime, nullptr,
                                                          nullptr};
        static const wl_data_device_listener device_events{
            [](void* data, wl_data_device*, wl_data_offer* offer) {
                auto& next = static_cast<TerminalClipboard*>(data)->pending;
                next.reset();
                next.handle = offer;
                wl_data_offer_add_listener(offer, &formats_event, &next);
            },
            [](void* data, wl_data_device*, uint32_t serial, wl_surface*, wl_fixed_t, wl_fixed_t,
               wl_data_offer* offer) {
                if (offer)
                    wl_data_offer_accept(offer, serial, nullptr);
                static_cast<TerminalClipboard*>(data)->pending.reset();
            },
            [](void*, wl_data_device*) {},
            [](void*, wl_data_device*, uint32_t, wl_fixed_t, wl_fixed_t) {},
            [](void*, wl_data_device*) {},
            [](void* data, wl_data_device*, wl_data_offer* offer) {
                auto& self = *static_cast<TerminalClipboard*>(data);
                self.clipboard.reset();
                if (offer) {
                    self.clipboard = self.pending;
                    self.pending = {};
                }
            },
        };
        static const zwp_primary_selection_offer_v1_listener primary_mime{
            Offer<zwp_primary_selection_offer_v1>::mime};
        static const zwp_primary_selection_device_v1_listener primary_events{
            [](void* data, zwp_primary_selection_device_v1*,
               zwp_primary_selection_offer_v1* offer) {
                auto& next = static_cast<TerminalClipboard*>(data)->incoming;
                next.reset();
                next.handle = offer;
                zwp_primary_selection_offer_v1_add_listener(offer, &primary_mime, &next);
            },
            [](void* data, zwp_primary_selection_device_v1*,
               zwp_primary_selection_offer_v1* offer) {
                auto& self = *static_cast<TerminalClipboard*>(data);
                self.primary.reset();
                if (offer) {
                    self.primary = self.incoming;
                    self.incoming = {};
                }
            },
        };
        if (manager) {
            device = wl_data_device_manager_get_data_device(manager, seat);
            if (!device || wl_data_device_add_listener(device, &device_events, this))
                return false;
        }
        if (primary_manager) {
            primary_device =
                zwp_primary_selection_device_manager_v1_get_device(primary_manager, seat);
            if (!primary_device ||
                zwp_primary_selection_device_v1_add_listener(primary_device, &primary_events, this))
                return false;
        }
        return true;
    }

    void leave() {
        clipboard.reset();
        primary.reset();
        stop_reading();
    }

    void publish(bool use_primary, uint32_t serial, const char* data, size_t length) {
        if (!length || !(use_primary ? primary_device != nullptr : device != nullptr))
            return;
        auto* text = static_cast<Text*>(malloc(sizeof(Text)));
        if (!text)
            return;
        *text = {this, sources, static_cast<char*>(malloc(length)), length, 1};
        if (!text->data) {
            free(text);
            return;
        }
        memcpy(text->data, data, length);
        sources = text;
        if (use_primary) {
            static const zwp_primary_selection_source_v1_listener events{
                [](void* t, zwp_primary_selection_source_v1*, const char* type, int fd) {
                    send(static_cast<Text*>(t), type, fd);
                },
                [](void* t, zwp_primary_selection_source_v1* source) {
                    zwp_primary_selection_source_v1_destroy(source);
                    cancelled(static_cast<Text*>(t));
                },
            };
            auto* source = zwp_primary_selection_device_manager_v1_create_source(primary_manager);
            if (!source) {
                cancelled(text);
                return;
            }
            zwp_primary_selection_source_v1_add_listener(source, &events, text);
            for (const char* format : formats)
                zwp_primary_selection_source_v1_offer(source, format);
            zwp_primary_selection_device_v1_set_selection(primary_device, source, serial);
        } else {
            static const wl_data_source_listener events{
                [](void*, wl_data_source*, const char*) {},
                [](void* t, wl_data_source*, const char* type, int fd) {
                    send(static_cast<Text*>(t), type, fd);
                },
                [](void* t, wl_data_source* source) {
                    wl_data_source_destroy(source);
                    cancelled(static_cast<Text*>(t));
                },
                nullptr,
                nullptr,
                nullptr,
            };
            auto* source = wl_data_device_manager_create_data_source(manager);
            if (!source) {
                cancelled(text);
                return;
            }
            wl_data_source_add_listener(source, &events, text);
            for (const char* format : formats)
                wl_data_source_offer(source, format);
            wl_data_device_set_selection(device, source, serial);
        }
    }

    bool supported(bool use_primary) const {
        return use_primary ? !!primary_device : !!device;
    }

    void request(bool use_primary) {
        int pipefd[2];
        if (!(use_primary ? primary.format : clipboard.format) || pipe2(pipefd, O_CLOEXEC))
            return;
        if (!fcntl(pipefd[0], F_SETFL, O_NONBLOCK)) {
            reader = pipefd[0];
            if (use_primary)
                zwp_primary_selection_offer_v1_receive(primary.handle, primary.format, pipefd[1]);
            else
                wl_data_offer_receive(clipboard.handle, clipboard.format, pipefd[1]);
        } else
            close(pipefd[0]);
        close(pipefd[1]);
    }

    void stop_reading() {
        if (reader >= 0) {
            close(reader);
            reader = -1;
        }
    }

    // Dispatch is single threaded. No callback can change the array between
    // prepare and handling poll results. A blocked PTY backpressures the pipe.
    pollfd* prepare(bool receiving) {
        polls[2] = {receiving ? reader : -1, POLLIN, 0};
        return polls;
    }

    size_t descriptors() const {
        return count || polls[2].fd >= 0 ? base + count : base - 1;
    }

    void flush() {
        for (size_t i = count; i-- > 0;) {
            auto& fd = polls[base + i];
            if (!fd.revents)
                continue;
            auto& sender = writers[i];
            ssize_t n =
                write(fd.fd, sender.text->data + sender.done, sender.text->size - sender.done);
            if (n > 0) {
                sender.done += n;
                if (sender.done < sender.text->size)
                    continue;
            } else if (n < 0 && (errno == EAGAIN || errno == EINTR))
                continue;
            retire(i);
        }
    }

    ssize_t receive(char* dst, size_t size) {
        if (!polls[2].revents || polls[2].fd < 0)
            return -1;
        ssize_t n = read(reader, dst, size);
        if (n > 0 || (n < 0 && (errno == EAGAIN || errno == EINTR)))
            return n;
        stop_reading();
        return 0;
    }
};
