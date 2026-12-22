// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stddef.h>
#include <stdint.h>

namespace kernel::usb {
/// Internal typed identities, never raw hardware addresses or service authority.
/// The owner allocates monotonically increasing generations; exhaustion refuses
/// enrollment rather than wrapping an identity onto a stale reference.
struct DeviceId {
    uint32_t controller, slot;
    uint64_t generation;
};

struct InterfaceId {
    DeviceId device;
    uint8_t number, alternate;
};

struct EndpointId {
    InterfaceId interface;
    uint8_t address;
};

/// A slot can be recycled. Always present its generation with the slot number.
struct Ticket {
    uint32_t slot;
    uint64_t generation;
};
enum class Status { pending, success, stalled, disconnected, cancelled, timeout, failed };

struct Completion {
    Status status;
    size_t actual; ///< Bytes transferred, possibly fewer than requested.
    bool retired;  ///< Only this flag permits release, even after a timeout.
};

struct Setup {
    uint8_t type, request;
    uint16_t value, index, length;
};

/// Kernel-owned buffers only. The backend retains backing from successful submit
/// until release succeeds, including after timeout, cancellation and disconnect.
/// IN bytes become readable only on completion; OUT bytes are immutable while
/// submitted. Service adapters copy/validate metadata and retain their own buffers.
struct Request {
    EndpointId endpoint;
    Setup setup; // Used only for endpoint zero control transfers.
    void* buffer;
    size_t bytes;
    uint64_t deadline_ns;
};

/// Submission returns false without publishing ownership. Cancellation merely
/// requests retirement; only a completion with retired=true permits release.
/// Caller serialization and callback execution are ordinary-thread contracts;
/// no descriptor, terminal or IRQ spinlock may span these operations.
struct HostOperations {
    bool (*submit)(void*, const Request&, Ticket&);
    bool (*cancel)(void*, Ticket);
    Completion (*inspect)(void*, Ticket);
    bool (*release)(void*, Ticket);
};

struct HostController {
    void* context;
    HostOperations operations;
};

/// Matching is descriptive, not authorization. The bus owner must separately
/// grant the interface before bind. Disconnect closes admission before notifying
/// the class driver; completion tokens remain valid until hardware retirement.
struct InterfaceDescription {
    InterfaceId id;
    uint8_t device_class, subclass, protocol;
};

struct ClassOperations {
    bool (*match)(const InterfaceDescription&);
    bool (*bind)(void*, const InterfaceDescription&);
    void (*completed)(void*, Ticket, Completion);
    void (*disconnect)(void*, DeviceId);
};
}
