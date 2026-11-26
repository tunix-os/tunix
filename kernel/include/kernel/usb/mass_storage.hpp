#pragma once
#include <kernel/block.hpp>

namespace kernel::usb::storage {
/// BOT moves one SCSI command at a time. Payload and wrapper staging are DMA
/// buffers owned by the host controller and accessible only to its I/O owner.
class BulkOnly {
public:
    static constexpr unsigned payload_bytes = 64 * 1024;
    enum class Transfer { complete, stalled, lost };
    enum class Result { complete, command_failed, transport_failed };

    struct Link {
        void* context;
        uint8_t* wrapper;
        uint8_t* payload;
        Transfer (*transfer)(void*, bool in, bool payload, unsigned bytes, unsigned& actual);
        bool (*clear_halt)(void*, bool in);
    };

    bool identify(Link, block::Geometry&, char (&model)[41]);
    Result execute(Link, const block::Request&);
    /// Classify a failed command before issuing more I/O on cached geometry.
    Result check_failure(Link);

private:
    Result command(Link, const uint8_t*, unsigned, bool in, unsigned bytes,
                   unsigned minimum = 0);
    int sense_key(Link);
    bool ready(Link);
    uint32_t tag_ = 0;
};
}
