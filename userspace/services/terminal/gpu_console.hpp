// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <tunix/display_metadata.h>
#include <tunix/display_frame.h>
#include <tunix/display_pool.h>
#include "raster.hpp"
#include "screen.hpp"
#include "../control_packet.hpp"
#include "../display/lane_event.hpp"
#include "../../../data/driver-sdk/include/tunix/driver/display_pixels.hpp"
#include <tunix/display_layout.h>
#include <tunix/display_surface.h>
#include <tunix/ipc.h>
#include <sys/mman.h>
#include <stdlib.h>

extern "C" const uint8_t terminal_strike[], terminal_strike_end[];

namespace terminal_service {
/** VT-owner state. Each batch gets one release fence before its surface may
 * be written again. The cache describes pixels across VT switches. */
class GpuConsole {
    FontStrike font_;
    ColorRamps ramps_;

    struct Front {
        tunix_display_surface surface{};
        tunix::display::PresentationSlot* command{};
        uint32_t* cache{};
        uint64_t pixel_offset{};
        unsigned pitch_pixels{}, width{}, height{}, drawn_columns{}, drawn_rows{};
        unsigned cursor = UINT32_MAX, shape = TU_CURSOR_NONE;
    } front_;

    struct PooledFront {
        PooledFront* next{};
        tunix_display_source* source{};
        Front saved{};
    };

    tunix_display_pool* pool_{};
    PooledFront *fronts_{}, *drawing_{}, *visible_{};
    tunix::display::Damage* pool_damage_{};
    unsigned connector_{}, session_{};
    bool flexible_{};
    int fd_ = -1, metadata_scope_ = -1;
    uint64_t provider_{};
    void* own_ = MAP_FAILED;
    void* peer_ = MAP_FAILED;
    tunix::display::LaneEvent event_;
    uint64_t sequence_{};

    // A scanning controller can retain the current front until another source
    // displaces it. Keep a cell cache per source so partial paints compare
    // against the pixels which will actually be submitted.
    bool acquire_front() {
        PooledFront* slot = drawing_;
        if (!slot || tunix_display_source_ready(slot->source) != 1) {
            for (slot = fronts_; slot; slot = slot->next) {
                int ready = tunix_display_source_ready(slot->source);
                if (ready < 0)
                    return false;
                if (ready)
                    break;
            }
        }
        if (slot && slot == drawing_)
            return true;
        if (drawing_)
            drawing_->saved = front_;
        if (!slot) {
            slot = static_cast<PooledFront*>(calloc(1, sizeof(PooledFront)));
            if (!slot)
                return false;
            auto& image = slot->saved;
            image.width = front_.width;
            image.height = front_.height;
            image.cursor = UINT32_MAX;
            image.cache =
                static_cast<uint32_t*>(malloc(size_t(columns()) * rows() * sizeof(uint32_t)));
            uint32_t *pixels, pitch;
            if (!image.cache || tunix_display_pool_grow(pool_, &slot->source, &pixels, &pitch)) {
                free(image.cache);
                free(slot);
                return false;
            }
            image.pixel_offset = uintptr_t(pixels);
            image.pitch_pixels = pitch / sizeof(*pixels);
            slot->next = fronts_;
            fronts_ = slot;
        }
        drawing_ = slot;
        front_ = slot->saved;
        return true;
    }

    bool release_inactive() {
        const tunix_display_mode_request request{1, TU_DISPLAY_MODE_RELEASE, 0, 0, 0};
        uint32_t status{};
        return service::control::send(fd_, &request, sizeof(request)) == sizeof(request) &&
               readable() && recv(fd_, &status, sizeof(status), MSG_TRUNC) == sizeof(status) &&
               !status;
    }

    static void release(Front& front) {
        if (front.surface.address) {
            tunix_display_surface detach{
                1, sizeof(detach), TU_DISPLAY_DETACH, -1, 0, 0, front.surface.identity, 0};
            tunix_display_mapping(&detach);
        }
        free(front.cache);
        front = {};
    }

    static size_t command_pages(unsigned rows) {
        return (sizeof(tunix::display::PresentationSlot) + rows * sizeof(tunix::display::Damage) +
                4095) /
               4096;
    }

    int attach(Front& front, const tunix_display_linear_offer& layout, ssize_t received) {
        const auto& offer = layout.layout.surface;
        uint32_t stride;
        if (received < 0 || !offer.identity ||
            !tunix_display_decode_linear(&layout, size_t(received), session_, front.width,
                                         front.height, &stride, &front.pixel_offset) ||
            offer.bytes - offer.command_offset < command_pages(front.height / font_.height) * 4096)
            return EIO;
        front.pitch_pixels = stride / 4;
        tunix_display_surface surface{
            1, sizeof(surface), TU_DISPLAY_ATTACH, -1, 0, 0, offer.identity, 0};
        if (tunix_display_mapping(&surface))
            return errno;
        front.surface = surface;
        if (surface.bytes != offer.bytes)
            return EIO;
        front.command = reinterpret_cast<tunix::display::PresentationSlot*>(surface.address +
                                                                            offer.command_offset);
        front.cache =
            static_cast<uint32_t*>(malloc(size_t(front.width / font_.width) *
                                          (front.height / font_.height) * sizeof(*front.cache)));
        return front.cache ? 0 : ENOMEM;
    }

    bool readable(bool retiring = false) const {
        pollfd ready{fd_, POLLIN, 0};
        int result;
        do {
            result = poll(&ready, 1, 5000);
        } while (result < 0 && errno == EINTR);
        return result == 1 && (ready.revents & (POLLIN | (retiring ? POLLHUP : 0)));
    }

public:
#if TUNIX_GPU_CONSOLE_TEST
    uint64_t presented_batches{}, damaged_bytes{};
#endif
    unsigned columns() const {
        return front_.width / font_.width;
    }

    unsigned rows() const {
        return front_.height / font_.height;
    }

    unsigned width() const {
        return front_.width;
    }

    unsigned height() const {
        return front_.height;
    }

    bool flexible() const {
        return flexible_;
    }

    int query_mode(unsigned mode, uint64_t provider, uint64_t revision,
                   tunix_display_metadata& result) const {
        if (metadata_scope_ < 0)
            return ENOTSUP;
        if (provider && provider != provider_)
            return ESTALE;
        const tunix_display_query query{
            TU_DISPLAY_QUERY_METADATA, connector_, mode, 0, provider_, revision};
        return tunix_display_query_output(metadata_scope_, &query, &result) ? errno : 0;
    }

    unsigned connector() const {
        return connector_;
    }

    bool active() const {
        return pool_ || front_.command;
    }

    bool geometry(unsigned width, unsigned height, unsigned& cols, unsigned& lines) const {
        cols = width / font_.width;
        lines = height / font_.height;
        return cols && lines && cols <= UINT16_MAX && lines <= UINT16_MAX &&
               uint64_t(width) * 4 <= UINT32_MAX;
    }

    bool peer_connected() const {
        if (pool_)
            return tunix_display_pool_connected(pool_);
        if (!active())
            return false;
        char byte;
        const auto received = recv(fd_, &byte, 1, MSG_PEEK | MSG_DONTWAIT);
        return received > 0 || (received < 0 && (errno == EAGAIN || errno == EINTR));
    }

    bool close_pool() {
        const bool retired = tunix_display_pool_end(pool_) == 0;
        pool_ = nullptr;
        if (drawing_)
            drawing_->saved = front_;
        while (fronts_) {
            auto* slot = fronts_;
            fronts_ = slot->next;
            free(slot->saved.cache);
            free(slot);
        }
        visible_ = drawing_ = nullptr;
        free(pool_damage_);
        pool_damage_ = nullptr;
        front_ = {};
        return retired;
    }

    void close_session() {
        if (pool_)
            close_pool();
        release(front_);
        if (own_ != MAP_FAILED)
            munmap(own_, 4096);
        if (peer_ != MAP_FAILED)
            munmap(peer_, 4096);
        own_ = peer_ = MAP_FAILED;
        if (fd_ >= 0)
            close(fd_);
        fd_ = -1;
        if (metadata_scope_ >= 0)
            close(metadata_scope_);
        metadata_scope_ = -1;
        sequence_ = 0;
    }

    bool park() {
        if (!active())
            return false;
        if (pool_) {
            const bool retired = close_pool();
            close_session();
            return retired;
        }
        release(front_);
        const char stop = 0;
        char ack;
        const bool retired = service::control::send(fd_, &stop, 1) == 1 && readable(true) &&
                             recv(fd_, &ack, 1, 0) == 0;
        close_session();
        return retired;
    }

    bool enroll(int scope) {
        if (!font_.load(terminal_strike,
                        uintptr_t(terminal_strike_end) - uintptr_t(terminal_strike)))
            return false;
        fd_ = tunix_service_connect(scope, "display", SOCK_NONBLOCK);
        if (fd_ < 0 || !readable())
            return false;
        // Size from the discovery record before consuming the packet.
        char first;
        const auto bytes = recv(fd_, &first, 1, MSG_TRUNC | MSG_PEEK);
        if (bytes < ssize_t(sizeof(tunix_display_inventory)))
            return false;
        auto* inventory = static_cast<tunix_display_inventory*>(malloc(bytes));
        if (!inventory)
            return false;
        tunix_display_open request{};
        tunix_display_connector chosen{};
        if (recv(fd_, inventory, bytes, MSG_TRUNC) == bytes && inventory->version == 1 &&
            size_t(bytes) - sizeof(*inventory) ==
                uint64_t(inventory->count) * sizeof(tunix_display_connector)) {
            const auto* connectors =
                reinterpret_cast<const tunix_display_connector*>(inventory + 1);
            unsigned selected = UINT32_MAX;
            for (unsigned i = 0; i < inventory->count; ++i)
                if (connectors[i].enabled & TU_DISPLAY_SEAT_OUTPUT)
                    selected = i;
            for (unsigned i = 0; i < inventory->count; ++i) {
                if (selected != UINT32_MAX && i != selected)
                    continue;
                const auto& c = connectors[i];
                if (!(c.enabled & 1) || c.width < font_.width || c.height < font_.height ||
                    c.width / font_.width > UINT16_MAX || c.height / font_.height > UINT16_MAX)
                    continue;
                chosen = c;
                front_.width = c.width;
                front_.height = c.height;
                connector_ = i;
                flexible_ = c.enabled & TU_DISPLAY_CUSTOM_SIZE;
                session_ = tunix_display_software_session(c.enabled);
                request = {
                    session_, i, c.width, c.height, inventory->provider, command_pages(rows())};
                break;
            }
        }
        free(inventory);
        provider_ = request.provider;
        if ((chosen.enabled & TU_DISPLAY_HAS_METADATA) && (metadata_scope_ = dup(scope)) < 0)
            return false;
        // Keep the transactional resize session on providers which implement
        // it. A pool-only provider can retain sources through displacement.
        if ((chosen.enabled & TU_DISPLAY_POOL_AVAILABLE) &&
            !(chosen.enabled & TU_DISPLAY_LINEAR_AVAILABLE)) {
            close(fd_);
            fd_ = -1;
            tunix_display_metadata metadata{};
            if (tunix_display_pool_begin(scope, connector_, &metadata, &pool_))
                return false;
            if (metadata.provider != provider_ || metadata.width != front_.width ||
                metadata.height != front_.height)
                return false;
            flexible_ = false;
            pool_damage_ = static_cast<tunix::display::Damage*>(
                malloc(size_t(rows()) * sizeof(*pool_damage_)));
            return pool_damage_ && acquire_front();
        }
        if (!request.version ||
            tunix_display_request_output(scope, fd_, &request, &chosen, nullptr) || !readable())
            return false;
        tunix_display_linear_offer offer{};
        service::control::Received submits, completions;
        const auto received = service::control::receive(fd_, &offer, sizeof(offer), submits);
        if (received < ssize_t(sizeof(offer.layout.surface)) || offer.layout.surface.error ||
            submits.count != 1 || !readable())
            return false;
        uint64_t identity{};
        if (service::control::receive(fd_, &identity, sizeof(identity), completions) !=
                sizeof(identity) ||
            identity != offer.layout.surface.identity || completions.count != 1)
            return false;
        if (attach(front_, offer, received))
            return false;
        own_ = mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, submits.descriptors[0], 0);
        peer_ = mmap(nullptr, 4096, PROT_READ, MAP_SHARED, completions.descriptors[0], 0);
        if (own_ == MAP_FAILED || peer_ == MAP_FAILED)
            return false;
        event_.bind(static_cast<tunix::service::DirectionalState*>(own_),
                    static_cast<const tunix::service::DirectionalState*>(peer_));
        return true;
    }

    /** Paint a privately prepared screen into the candidate. Only install its
     * geometry after the driver confirms SET_SCANOUT and retires the old front. */
    int modeset(unsigned width, unsigned height, Screen& screen, unsigned cursor,
                const tunix_display_metadata* timing) {
        if (pool_)
            return ENOTSUP;
        tunix_display_mode_request request{1, TU_DISPLAY_MODE_PREPARE, width, height,
                                           command_pages(height / font_.height)};
        tunix_display_linear_offer offer{};
        tunix_display_timing_request checked{request, 0, 0, 0};
        if (timing) {
            checked.mode.version = 2;
            checked.revision = timing->revision;
            checked.output = timing->output;
            checked.timing = timing->timing;
        }
        const size_t bytes = timing ? sizeof(checked) : sizeof(request);
        if (service::control::send(fd_, &checked, bytes) != ssize_t(bytes) || !readable()) {
            close_session();
            return EIO;
        }
        const auto received = recv(fd_, &offer, sizeof(offer), MSG_TRUNC);
        if (received < ssize_t(sizeof(offer.layout.surface))) {
            close_session();
            return EIO;
        }
        if (offer.layout.surface.error)
            return offer.layout.surface.error;
        Front candidate{};
        candidate.width = width;
        candidate.height = height;
        if (const auto error = attach(candidate, offer, received)) {
            release(candidate);
            if (!release_inactive())
                close_session();
            return error;
        }
        auto previous = front_;
        front_ = candidate;
        uint32_t status{};
        if (!draw(screen, cursor, screen.cursor_shape) || !readable() ||
            recv(fd_, &status, sizeof(status), MSG_TRUNC) != sizeof(status)) {
            close_session();
            release(previous);
            return EIO;
        }
        if (status) {
            release(front_);
            front_ = previous;
        } else {
            release(previous);
        }
        if (!release_inactive()) {
            // A successful switch is still committed. Keep its logical grid
            // even when the provider disappears before acknowledging cleanup.
            close_session();
        }
        return status;
    }

    bool draw(Screen& screen, unsigned cursor, unsigned shape) {
        using namespace tunix::display;
        if (screen.width > columns() || screen.height > rows())
            return false;
        if (pool_ && drawing_ && drawing_ == visible_ && front_.drawn_columns == screen.width &&
            front_.drawn_rows == screen.height && cursor == front_.cursor &&
            shape == front_.shape) {
            unsigned y = 0;
            while (y < screen.height && !screen.dirty[y])
                ++y;
            if (y == screen.height)
                return true;
        }
        if (pool_ && !acquire_front())
            return false;
        auto* damage = pool_ ? pool_damage_ : reinterpret_cast<Damage*>(front_.command + 1);
        auto* pixels = reinterpret_cast<uint32_t*>(front_.surface.address + front_.pixel_offset);
        const bool full = !front_.drawn_columns || screen.width != front_.drawn_columns ||
                          screen.height != front_.drawn_rows;
        if (full && front_.drawn_columns) {
            for (unsigned y = 0; y < front_.height; ++y)
                memset(pixels + size_t(y) * front_.pitch_pixels, 0,
                       size_t(front_.width) * sizeof(*pixels));
        }
        front_.drawn_columns = screen.width;
        front_.drawn_rows = screen.height;
        const bool cursor_changed = cursor != front_.cursor || shape != front_.shape;
        unsigned count = 0;
        for (unsigned y = 0; y < screen.height; ++y) {
            if ((!pool_ || visible_ == drawing_) && !full && !screen.dirty[y] &&
                (!cursor_changed ||
                 (y != cursor / screen.width && y != front_.cursor / screen.width)))
                continue;
            unsigned left = screen.width, right = 0;
            for (unsigned x = 0; x < screen.width; ++x) {
                const auto index = y * screen.width + x;
                const auto cell = screen.cells[index];
                const unsigned overlay = index == cursor ? shape : unsigned(TU_CURSOR_NONE);
                if (!full && front_.cache[index] == cell &&
                    overlay == (index == front_.cursor ? front_.shape : unsigned(TU_CURSOR_NONE)))
                    continue;
                paint_cell(font_, ramps_,
                           pixels + size_t(y) * font_.height * front_.pitch_pixels +
                               x * font_.width,
                           front_.pitch_pixels, cell, overlay);
                front_.cache[index] = cell;
                if (x < left)
                    left = x;
                right = x + 1;
            }
            screen.dirty[y] = false;
            if (right == 0)
                continue;
            Damage rect{left * font_.width, y * font_.height, (right - left) * font_.width,
                        font_.height};
            if (count && damage[count - 1].x == rect.x && damage[count - 1].width == rect.width &&
                damage[count - 1].y + damage[count - 1].height == rect.y)
                damage[count - 1].height += rect.height;
            else
                damage[count++] = rect;
        }
        front_.cursor = cursor;
        front_.shape = shape;
        if (!count && (!pool_ || visible_ == drawing_))
            return true;
#if TUNIX_GPU_CONSOLE_TEST
        ++presented_batches;
        if (full)
            damaged_bytes += uint64_t(front_.width) * front_.height * 4;
        else
            for (unsigned i = 0; i < count; ++i)
                damaged_bytes += uint64_t(damage[i].width) * damage[i].height * 4;
#endif
        if (pool_) {
            if (tunix_display_source_submit(drawing_->source, damage, full ? 0 : count) ||
                tunix_display_pool_accept(pool_))
                return false;
            visible_ = drawing_;
            return true;
        }
        front_.command->count = full ? 0 : count;
        front_.command->flags = full ? PresentationSlot::full : 0;
        front_.command->content = ++sequence_;
        __atomic_store_n(&front_.command->sequence, sequence_, __ATOMIC_RELEASE);
        timespec now{};
        return !clock_gettime(CLOCK_MONOTONIC, &now) && !event_.publish() &&
               event_.await(sequence_, fd_, uint64_t(now.tv_sec + 3) * 1000000000 + now.tv_nsec);
    }
};
}
