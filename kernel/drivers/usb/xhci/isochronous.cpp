// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// xHCI §§4.9, 4.14 and 6.4.1.3, USB 2.0 §5.6. Interval and burst
// handling follow Linux drivers/usb/host/{xhci-mem,xhci-ring}.c. USB 2
// isochronous packets occupy one TD each. The class driver supplies the
// lengths, never a ring address, cycle bit, slot number or arbitrary setup.
#include "internal.hpp"
#include <kernel/clock.hpp>
#include <kernel/debug.hpp>
#include <kernel/usb/xhci_completion.hpp>
#include <tunix/abi.h>

namespace kernel::usb::xhci::detail {
using Device = Controller::Device;

struct Iso {
    Iso* next{};
    audio::Stream* stream{};
    EndpointDescription pipe{};
    IsoRing ring;
    unsigned first{}, index{}, partial{};
    uint64_t issued{};
    bool configured{}, selected{}, stopping{};
};

namespace {
template <class T> T* make() {
    auto* p = memory::allocate(sizeof(T), alignof(T));
    return p ? new (p) T{} : nullptr;
}

void destroy(Iso* iso) {
    if (iso->stream)
        iso->stream->release();
    iso->~Iso();
    memory::deallocate(iso);
}

unsigned state(Controller& c, Device& d, unsigned index) {
    auto* ctx = reinterpret_cast<volatile const uint32_t*>(page(c, d.page + 1));
    return ctx[(c.capability.context64 ? 16 : 8) * index] & 7;
}

// Only the class clock-frequency selector of a declared UAC2 Clock
// Source is readable. Never relay a caller-supplied USB control packet.
bool clock_source(const audio::Device& device, const tunix_usb_audio_clock& req) {
    if (!req.clock || req.reserved)
        return false;
    bool control = false;
    DescriptorCursor cursor(device.configuration.data, device.configuration.size);
    Descriptor d;
    while (cursor.next(d) == Walk::descriptor) {
        const auto* b = d.bytes;
        if (d.type == 4)
            control = d.length >= 9 && b[2] == req.control && !b[3] && b[5] == 1 && b[6] == 1 &&
                      b[7] == 0x20;
        else if (control && d.type == 0x24 && d.length >= 8 && b[2] == 10 && b[3] == req.clock &&
                 (b[5] & 1))
            return true;
    }
    return false;
}

bool get_clock(Controller& c, Device& d, audio::Request& req, long& error) {
    auto& r = req.clock;
    if (!clock_source(*d.audio_device, r))
        return true;
    size_t actual;
    bool stalled;
    if (!control(c, d, {0xa1, 1, 0x100, uint16_t(r.control | (r.clock << 8)), 4}, actual, &stalled))
        return false;
    if (stalled || actual != 4)
        return true;
    auto* data = page(c, d.page + 3);
    r.frequency =
        data[0] | uint32_t(data[1]) << 8 | uint32_t(data[2]) << 16 | uint32_t(data[3]) << 24;
    error = r.frequency ? 0 : -TU_EIO;
    return true;
}

// A claim may change only a USB AudioStreaming interface with a zero
// bandwidth idle setting. Never displace a composite gadget's HID or BOT
// pipe. Explicit feedback endpoints need paired scheduling and are skipped.
bool select(const audio::Device& device, const tunix_usb_audio_open& r, EndpointDescription& ep) {
    if (!r.alternate || !r.packets || !r.depth || r.depth > IsoRing::capacity / r.packets ||
        r.frequency > 0xffffff || (r.protocol && r.frequency))
        return false;
    Configuration cfg;
    if (!configuration(device.configuration.data, device.configuration.size, cfg))
        return false;
    bool idle = false, found = false;
    for (size_t i = 0; i < cfg.alternate_count; ++i) {
        const auto& a = cfg.alternates[i];
        if (a.number != r.interface_number) {
            if (a.initial)
                for (unsigned n = 0; n < a.endpoint_count; ++n)
                    if (a.endpoints[n].address == r.endpoint)
                        return false;
            continue;
        }
        if (!streaming(a) || r.protocol != a.protocol)
            return false;
        if (!a.alternate && !a.endpoint_count)
            idle = true;
        if (a.alternate == r.alternate && a.endpoint_count == 1) {
            ep = a.endpoints[0];
            found = ep.address == r.endpoint && (ep.attributes & 3) == 1 && !(ep.attributes & 0x30);
        }
    }
    return idle && found;
}

bool configure(Controller& c, Device& d, Iso& iso, bool enable, Trb& done) {
    return isochronous_context(page(c, d.page), 4096, c.capability.context64, page(c, d.page + 1),
                               d.rate, iso.pipe, enable ? iova(iso.first) : 0) &&
           command(c, {iova(d.page), 0, (12u << 10) | (uint32_t(d.slot) << 24)}, done);
}

bool deactivate(Controller& c, Device& d, Iso& iso) {
    iso.stopping = true;
    iso.stream->disconnect();
    Trb done;
    if (iso.configured) {
        if (state(c, d, iso.index) == 1 &&
            !command(c, {0, 0, (15u << 10) | (iso.index << 16) | (uint32_t(d.slot) << 24)}, done))
            return false;
        if (!configure(c, d, iso, false, done) || state(c, d, iso.index))
            return false;
    }
    if (iso.selected && !d.retiring) {
        size_t actual;
        bool stalled;
        if (!control(c, d, {1, 11, 0, iso.stream->request.interface_number, 0}, actual, &stalled))
            return false;
    }
    return true;
}

bool remove(Controller& c, Iso*& slot) {
    auto* iso = slot;
    // Only after a drop-context completion or Disable Slot. File users may
    // still pin the pages, so unmap IOVAs here and defer freeing the CPU
    // allocation to the stream's last reference.
    if (!unmap_dma(c, iso->first, iso->stream->memory.count))
        return false;
    slot = iso->next;
    destroy(iso);
    return true;
}

bool activate(Controller& c, Device& d, audio::Request& req, long& error) {
    auto& r = req.open;
    EndpointDescription ep{};
    if (!select(*d.audio_device, r, ep))
        return true;
    const unsigned index = (ep.address & 15) * 2 + (ep.address >> 7);
    if (state(c, d, index)) {
        error = -TU_EBUSY;
        return true;
    }
    for (auto* live = d.isochronous; live; live = live->next) {
        if (live->stream->request.interface_number == r.interface_number || live->index == index) {
            error = -TU_EBUSY;
            return true;
        }
    }
    const unsigned first =
        c.iso_page + c.iso_stride * ((d.slot - 1) * endpoint_directions + index - 2);
    const auto slots = r.packets * r.depth;
    if (!isochronous_context(page(c, d.page), 4096, c.capability.context64, page(c, d.page + 1),
                             d.rate, ep, iova(first)))
        return true;
    const unsigned maximum = (ep.packet & 2047) * (1 + (ep.packet >> 11));
    unsigned stride = 1;
    while (stride < maximum)
        stride *= 2;
    const unsigned pages = 1 + (stride * slots + 4095) / 4096;
    if (pages > c.iso_stride) {
        error = -TU_ENOSPC;
        return true;
    }

    error = -TU_ENOMEM;
    auto* iso = make<Iso>();
    if (!iso)
        return true;
    auto* s = iso->stream = make<audio::Stream>();
    if (!s || !s->batches.allocate(r.depth) || !s->lengths.allocate(slots)) {
        destroy(iso);
        return true;
    }
    s->worker = d.audio_device->worker;
    s->maximum = maximum;
    s->stride = stride;
    s->request = r;
    iso->pipe = ep;
    iso->index = index;
    iso->first = first;
    iso->next = d.isochronous;
    d.isochronous = iso;
    if (!allocate_dma(c, s->memory, first, pages)) {
        if (s->memory.base)
            return false;
        d.isochronous = iso->next;
        destroy(iso);
        return true;
    }
    if (!iso->ring.initialize(static_cast<Trb*>(s->memory.base), iova(first)))
        return false;

    // Reserve periodic bandwidth before selecting the streaming alternate.
    // A bandwidth refusal has a known outcome. A timeout does not.
    error = -TU_EIO;
    Trb done{};
    if (!configure(c, d, *iso, true, done)) {
        if (done.status >> 24 != 8 || state(c, d, index))
            return false;
        error = -TU_ENOSPC;
        return remove(c, d.isochronous);
    }
    iso->configured = true;
    size_t actual;
    bool stalled;
    if (!control(c, d, {1, 11, r.alternate, r.interface_number, 0}, actual, &stalled))
        return false;
    iso->selected = !stalled;
    if (!stalled && r.frequency) {
        auto* data = page(c, d.page + 3);
        for (unsigned i = 0; i < 3; ++i)
            data[i] = uint8_t(r.frequency >> (8 * i));
        if (!control(c, d, {0x22, 1, 0x100, r.endpoint, 3}, actual, &stalled))
            return false;
    }
    if (stalled)
        return deactivate(c, d, *iso) && remove(c, d.isochronous);
    __atomic_add_fetch(&s->references, 1u, __ATOMIC_RELAXED);
    req.stream = s;
    error = 0;
    return true;
}

bool pump(Controller& c, Device& d, Iso& iso) {
    auto& s = *iso.stream;
    const auto until = __atomic_load_n(&s.submitted, __ATOMIC_ACQUIRE);
    if (until == iso.issued)
        return true;
    const auto packets = s.request.packets;
    while (iso.issued != until) {
        const auto first = unsigned(iso.issued % s.request.depth) * packets;
        if (!iso.ring.issue(iova(iso.first + 1) + first * s.stride, s.stride,
                            s.lengths.data + first, packets, iso.pipe.packet & 2047, s.input()))
            return false;
        ++iso.issued;
    }
    asm volatile("sfence" ::: "memory");
    write(c, c.capability.doorbells + 4 * d.slot, iso.index);
    return true;
}
} // namespace

bool handle_iso(Controller& c, Device& d, const Trb& event, bool& matched) {
    matched = false;
    const unsigned endpoint = (event.control >> 16) & 31;
    for (auto* iso = d.isochronous; iso; iso = iso->next) {
        if (iso->index != endpoint)
            continue;
        matched = true;
        auto& s = *iso->stream;
        const auto code = event.status >> 24;
        const auto residual = event.status & 0xffffff;
        // The controller reports an empty isochronous ring after the
        // final scheduled service interval. This is not a data TD.
        if (code == (s.input() ? 15u : 14u))
            return !event.parameter || iso->ring.contains(event.parameter);
        if (disabled_doorbell(event, d.retiring || iso->stopping, d.slot, endpoint))
            return true;
        if (!iso->ring.contains(event.parameter))
            return false;
        if (d.retiring || iso->stopping)
            return true;
        const auto status = read(c, c.capability.operation + 0x400 + 16 * (d.port - 1));
        if (!(status & 1)) {
            close_root(c, d.port);
            return true;
        }
        auto n = iso->ring.complete(event.parameter);
        if (!n)
            return false;
        // A successful event retires preceding TDs with no IOC. An ISP
        // event gives the residual for the *last* packet in this span.
        asm volatile("lfence" ::: "memory");
        const auto count = s.request.packets;
        while (n) {
            --n;
            const auto seq = __atomic_load_n(&s.completed, __ATOMIC_RELAXED);
            const auto slot = seq % s.request.depth;
            auto& b = s.batches[slot];
            auto& bytes = s.lengths[slot * count + iso->partial];
            if (!n && code != 1) {
                if (code == 13 && residual <= bytes && s.input())
                    bytes -= residual;
                else {
                    ++b.lost;
                    bytes = 0;
                }
            }
            if (++iso->partial == count) {
                iso->partial = 0;
                b.time = clock::now();
                __atomic_store_n(&s.completed, seq + 1, __ATOMIC_RELEASE);
                s.events.notify();
            }
        }
        return true;
    }
    return true;
}

bool prepare_audio(Controller& c, Device& d, const Configuration& cfg, const uint8_t* data,
                   size_t size, uint16_t vendor, uint16_t product) {
    if (d.rate != Speed::full && d.rate != Speed::high)
        return true;
    for (size_t i = 0; i < cfg.alternate_count; ++i) {
        auto& a = cfg.alternates[i];
        if (!streaming(a) || !a.alternate || !a.endpoint_count)
            continue;
        auto* device = make<audio::Device>();
        if (!device)
            return true;
        if (!device->configuration.allocate(size)) {
            device->release();
            return true;
        }
        __builtin_memcpy(device->configuration.data, data, size);
        device->description = {d.observation,    0,       uint32_t(size),
                               vendor,           product, d.rate == Speed::full ? 1000u : 8000u,
                               IsoRing::capacity};
        device->worker = {&c.wake, &c.service_work};
        d.audio_device = device;
        return set_configuration(c, d, cfg.value);
    }
    return true;
}

void close_audio(Device& d) {
    if (d.audio_device) {
        audio::withdraw(*d.audio_device);
        d.audio_device->release();
        d.audio_device = nullptr;
    }
    for (auto* i = d.isochronous; i; i = i->next)
        i->stream->disconnect();
}

bool release_audio(Controller& c, Device& d) {
    close_audio(d);
    while (d.isochronous)
        if (!remove(c, d.isochronous))
            return false;
    return true;
}

static bool service_pipes(Controller& c, Device& d) {
    for (auto** slot = &d.isochronous; *slot && !d.retiring;) {
        auto& iso = **slot;
        if (__atomic_load_n(&iso.stream->closed, __ATOMIC_ACQUIRE)) {
            if (!deactivate(c, d, iso) || !remove(c, *slot))
                return false;
            continue;
        }
        if (!pump(c, d, iso))
            return false;
        slot = &iso.next;
    }
    return true;
}

bool service_audio(Controller& c) {
    for (auto& d : c.devices) {
        if (!d.audio_device || d.retiring)
            continue;

        // Select this turn's command *before* the close sweep. A driver
        // can close an idle pipe and immediately reopen the interface. A
        // later claim must either see that retirement or wait for the next
        // sweep. A second live owner still gets EBUSY.
        auto* req = d.audio_device->take();
        bool ok = service_pipes(c, d);
        if (req) {
            // The local request reference survives a disconnect observed
            // while waiting for Stop Endpoint or Configure Endpoint.
            long error = -TU_ENODEV;
            if (ok && !d.retiring && d.audio_device &&
                !__atomic_load_n(&req->abandoned, __ATOMIC_ACQUIRE)) {
                error = -TU_EINVAL;
                ok = req->clock.id ? get_clock(c, d, *req, error) : activate(c, d, *req, error);
            }
            req->finish(ok ? error : -TU_EIO);
            // One setup command per device per turn. HID, storage and
            // already running streams must make progress between commands.
            if (d.audio_device)
                d.audio_device->worker.kick();
        }
        if (!ok && !d.retiring)
            return false;
    }
    return true;
}
} // namespace kernel::usb::xhci::detail
