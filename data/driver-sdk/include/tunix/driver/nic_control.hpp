// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "nic_contract.hpp"
#include <string.h>

namespace network::nic {
/** Framing/identity gate for a private snapshot of one control seqpacket.
 * Construct from trusted admission, never from the first peer message. Decoding
 * grants no authority: the caller still validates transferred object rights,
 * geometry/aliasing, quotas and state before applying an operation. On failure,
 * close the connection and dispose of ALL transferred handles, including extras.
 * No partial payload or unaligned cast escapes to the dispatcher.
 */
class ControlDecoder {
public:
    struct Request {
        Control header{};
        Setup setup{};
        Bank bank{};
        RegisterBuffer buffer{};
        Cancel cancel{};
    };

    explicit ControlDecoder(Identity expected) : expected_(expected) {
        closed_ = !expected.driver_instance || !expected.attachment || !expected.queue;
    }

    ControlDecoder(const ControlDecoder&) = delete;
    ControlDecoder& operator=(const ControlDecoder&) = delete;

    bool decode(const void* snapshot, size_t bytes, unsigned handles, Request& output) {
        if (closed_)
            return false;
        Request result;
        if (!snapshot || bytes < sizeof(Control) || bytes > sizeof(Control) + sizeof(Setup))
            return fail();
        memcpy(&result.header, snapshot, sizeof(Control));
        const auto& header = result.header;
        if (header.abi_version != version || header.flags || header.error || header.reserved[0] ||
            header.reserved[1] || !header.request || header.request <= last_ ||
            header.identity.driver_instance != expected_.driver_instance ||
            header.identity.attachment != expected_.attachment ||
            header.identity.queue != expected_.queue ||
            header.payload_bytes != bytes - sizeof(Control))
            return fail();
        unsigned expected_handles = 0;
        size_t payload = 0;
        switch (header.operation) {
        case ControlOperation::setup:
            payload = sizeof(Setup);
            expected_handles = 0; // Components are already bound by kernel enrollment.
            break;
        case ControlOperation::register_bank:
        case ControlOperation::unregister_bank:
            payload = sizeof(Bank);
            expected_handles = header.operation == ControlOperation::register_bank;
            break;
        case ControlOperation::register_buffer:
            payload = sizeof(RegisterBuffer);
            expected_handles = 1;
            break;
        case ControlOperation::unregister_buffer:
            payload = sizeof(RegisterBuffer);
            break;
        case ControlOperation::cancel:
        case ControlOperation::drain:
            payload = sizeof(Cancel);
            break;
        case ControlOperation::query:
        case ControlOperation::close:
            break;
        default:
            return fail();
        }
        if (header.payload_bytes != payload || handles != expected_handles)
            return fail();
        const auto* body = static_cast<const uint8_t*>(snapshot) + sizeof(Control);
        switch (header.operation) {
        case ControlOperation::register_bank:
        case ControlOperation::unregister_bank:
            memcpy(&result.bank, body, sizeof(Bank));
            if (!result.bank.first || !result.bank.count)
                return fail();
            break;
        case ControlOperation::setup:
            memcpy(&result.setup, body, sizeof(Setup));
            if (result.setup.reserved ||
                (result.setup.features & ~(shared_notifications | tcp4_segmentation)) ||
                (result.setup.features && result.setup.direction != 1))
                return fail();
            break;
        case ControlOperation::register_buffer:
        case ControlOperation::unregister_buffer:
            memcpy(&result.buffer, body, sizeof(RegisterBuffer));
            if (result.buffer.reserved ||
                (header.operation == ControlOperation::unregister_buffer &&
                 (result.buffer.access || result.buffer.offset || result.buffer.extent)))
                return fail();
            break;
        case ControlOperation::cancel:
        case ControlOperation::drain:
            memcpy(&result.cancel, body, sizeof(Cancel));
            if (result.cancel.reserved)
                return fail();
            break;
        case ControlOperation::query:
        case ControlOperation::close:
            break;
        }
        last_ = header.request;
        output = result;
        return true;
    }

    bool closed() const {
        return closed_;
    }

private:
    bool fail() {
        closed_ = true;
        return false;
    }

    const Identity expected_;
    uint64_t last_{};
    bool closed_{};
};
}
