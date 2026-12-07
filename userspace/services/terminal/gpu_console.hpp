#pragma once
#include "raster.hpp"
#include "screen.hpp"
#include "../control_packet.hpp"
#include "../display/lane_event.hpp"
#include "../display/presentation.hpp"
#include <tunix/display_inventory.h>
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
        unsigned width{}, height{}, drawn_columns{}, drawn_rows{};
        unsigned cursor = UINT32_MAX, shape = TU_CURSOR_NONE;
    } front_;
    unsigned connector_{};
    int fd_ = -1;
    void* own_ = MAP_FAILED;
    void* peer_ = MAP_FAILED;
    tunix::display::LaneEvent event_;
    uint64_t sequence_{};

    bool release_inactive() {
        const tunix_display_mode_request request{1, TU_DISPLAY_MODE_RELEASE, 0, 0, 0};
        uint32_t status{};
        return service::control::send(fd_, &request, sizeof(request)) == sizeof(request) &&
               readable() && recv(fd_, &status, sizeof(status), MSG_TRUNC) == sizeof(status) && !status;
    }

    static void release(Front& front) {
        if (front.surface.address) {
            tunix_display_surface detach{1, sizeof(detach), TU_DISPLAY_DETACH, -1, 0, 0,
                                         front.surface.identity, 0};
            tunix_display_mapping(&detach);
        }
        free(front.cache);
        front = {};
    }

    static size_t command_pages(unsigned rows) {
        return (sizeof(tunix::display::PresentationSlot) +
                rows * sizeof(tunix::display::Damage) + 4095) / 4096;
    }

    int attach(Front& front, const tunix_display_offer& offer) {
        if (offer.version != 1 || !offer.identity || offer.command_offset / 4 / front.width < front.height ||
            offer.command_offset > offer.bytes ||
            offer.bytes - offer.command_offset < command_pages(front.height / font_.height) * 4096)
            return EIO;
        tunix_display_surface surface{1, sizeof(surface), TU_DISPLAY_ATTACH, -1, 0, 0, offer.identity, 0};
        if (tunix_display_mapping(&surface))
            return errno;
        front.surface = surface;
        if (surface.bytes != offer.bytes)
            return EIO;
        front.command = reinterpret_cast<tunix::display::PresentationSlot*>(surface.address + offer.command_offset);
        front.cache = static_cast<uint32_t*>(malloc(
            size_t(front.width / font_.width) * (front.height / font_.height) * sizeof(*front.cache)));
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
    unsigned columns() const { return front_.width / font_.width; }
    unsigned rows() const { return front_.height / font_.height; }
    unsigned width() const { return front_.width; }
    unsigned height() const { return front_.height; }
    unsigned connector() const { return connector_; }
    bool active() const { return front_.command != nullptr; }

    bool geometry(unsigned width, unsigned height, unsigned& cols, unsigned& lines) const {
        cols = width / font_.width;
        lines = height / font_.height;
        return cols && lines && cols <= UINT16_MAX && lines <= UINT16_MAX &&
               height <= UINT32_MAX / (uint64_t(width) * 4);
    }

    bool peer_connected() const {
        if (!active()) return false;
        char byte;
        const auto received = recv(fd_, &byte, 1, MSG_PEEK | MSG_DONTWAIT);
        return received > 0 || (received < 0 && (errno == EAGAIN || errno == EINTR));
    }

    void close_session() {
        release(front_);
        if (own_ != MAP_FAILED) munmap(own_, 4096);
        if (peer_ != MAP_FAILED) munmap(peer_, 4096);
        own_ = peer_ = MAP_FAILED;
        if (fd_ >= 0) close(fd_);
        fd_ = -1;
        sequence_ = 0;
    }

    bool park() {
        if (!active())
            return false;
        release(front_);
        const char stop = 0;
        char ack;
        const bool retired = service::control::send(fd_, &stop, 1) == 1 && readable(true) &&
                             recv(fd_, &ack, 1, 0) == 0;
        close_session();
        return retired;
    }

    bool enroll(int scope) {
        if (!font_.load(terminal_strike, uintptr_t(terminal_strike_end) - uintptr_t(terminal_strike))) return false;
        fd_ = tunix_service_connect(scope, "display", SOCK_NONBLOCK);
        if (fd_ < 0 || !readable()) return false;
        // Size from the discovery record before consuming the packet.
        char first;
        const auto bytes = recv(fd_, &first, 1, MSG_TRUNC | MSG_PEEK);
        if (bytes < ssize_t(sizeof(tunix_display_inventory))) return false;
        auto* inventory = static_cast<tunix_display_inventory*>(malloc(bytes));
        if (!inventory) return false;
        tunix_display_open request{};
        if (recv(fd_, inventory, bytes, MSG_TRUNC) == bytes && inventory->version == 1 &&
            size_t(bytes) - sizeof(*inventory) == uint64_t(inventory->count) * sizeof(tunix_display_connector)) {
            const auto* connectors = reinterpret_cast<const tunix_display_connector*>(inventory + 1);
            for (unsigned i = 0; i < inventory->count; ++i) {
                const auto& c = connectors[i];
                if (!c.enabled || c.width < font_.width || c.height < font_.height ||
                    c.width / font_.width > UINT16_MAX || c.height / font_.height > UINT16_MAX) continue;
                front_.width = c.width;
                front_.height = c.height;
                connector_ = i;
                request = {1, i, c.width, c.height, inventory->provider, command_pages(rows())};
                break;
            }
        }
        free(inventory);
        if (!request.version || service::control::send(fd_, &request, sizeof(request)) != sizeof(request) ||
            !readable()) return false;
        tunix_display_offer offer{};
        service::control::Received submits, completions;
        if (service::control::receive(fd_, &offer, sizeof(offer), submits) != sizeof(offer) ||
            offer.error || submits.count != 1 || !readable()) return false;
        uint64_t identity{};
        if (service::control::receive(fd_, &identity, sizeof(identity), completions) != sizeof(identity) ||
            identity != offer.identity || completions.count != 1) return false;
        if (attach(front_, offer))
            return false;
        own_ = mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, submits.descriptors[0], 0);
        peer_ = mmap(nullptr, 4096, PROT_READ, MAP_SHARED, completions.descriptors[0], 0);
        if (own_ == MAP_FAILED || peer_ == MAP_FAILED) return false;
        event_.bind(static_cast<tunix::service::DirectionalState*>(own_),
                    static_cast<const tunix::service::DirectionalState*>(peer_));
        return true;
    }

    /** Paint a privately prepared screen into the candidate. Only install its
     * geometry after the driver confirms SET_SCANOUT and retires the old front. */
    int modeset(unsigned width, unsigned height, Screen& screen, unsigned cursor) {
        tunix_display_mode_request request{1, TU_DISPLAY_MODE_PREPARE, width, height,
                                           command_pages(height / font_.height)};
        tunix_display_offer offer{};
        if (service::control::send(fd_, &request, sizeof(request)) != sizeof(request) ||
            !readable() || recv(fd_, &offer, sizeof(offer), MSG_TRUNC) != sizeof(offer) ||
            offer.version != 1) {
            close_session();
            return EIO;
        }
        if (offer.error)
            return offer.error;
        Front candidate{};
        candidate.width = width;
        candidate.height = height;
        if (const auto error = attach(candidate, offer)) {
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
        if (screen.width > columns() || screen.height > rows()) return false;
        auto* damage = reinterpret_cast<Damage*>(front_.command + 1);
        auto* pixels = reinterpret_cast<uint32_t*>(front_.surface.address);
        const bool full = !front_.drawn_columns || screen.width != front_.drawn_columns || screen.height != front_.drawn_rows;
        if (full && front_.drawn_columns) memset(pixels, 0, size_t(front_.width) * front_.height * sizeof(*pixels));
        front_.drawn_columns = screen.width;
        front_.drawn_rows = screen.height;
        const bool cursor_changed = cursor != front_.cursor || shape != front_.shape;
        unsigned count = 0;
        for (unsigned y = 0; y < screen.height; ++y) {
            if (!full && !screen.dirty[y] &&
                (!cursor_changed || (y != cursor / screen.width && y != front_.cursor / screen.width)))
                continue;
            unsigned left = screen.width, right = 0;
            for (unsigned x = 0; x < screen.width; ++x) {
                const auto index = y * screen.width + x;
                const auto cell = screen.cells[index];
                const unsigned overlay = index == cursor ? shape : unsigned(TU_CURSOR_NONE);
                if (!full && front_.cache[index] == cell &&
                    overlay == (index == front_.cursor ? front_.shape : unsigned(TU_CURSOR_NONE))) continue;
                paint_cell(font_, ramps_, pixels + size_t(y) * font_.height * front_.width + x * font_.width,
                           front_.width, cell, overlay);
                front_.cache[index] = cell;
                if (x < left) left = x;
                right = x + 1;
            }
            screen.dirty[y] = false;
            if (right == 0) continue;
            Damage rect{left * font_.width, y * font_.height, (right - left) * font_.width, font_.height};
            if (count && damage[count-1].x == rect.x && damage[count-1].width == rect.width &&
                damage[count-1].y + damage[count-1].height == rect.y)
                damage[count-1].height += rect.height;
            else damage[count++] = rect;
        }
        front_.cursor = cursor;
        front_.shape = shape;
        if (!count) return true;
#if TUNIX_GPU_CONSOLE_TEST
        ++presented_batches;
        if (full) damaged_bytes += uint64_t(front_.width) * front_.height * 4;
        else for (unsigned i = 0; i < count; ++i)
            damaged_bytes += uint64_t(damage[i].width) * damage[i].height * 4;
#endif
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
