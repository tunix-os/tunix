#pragma once
#include <kernel/usb/reports.hpp>

namespace kernel::usb::runtime {
struct Output {
    Handle interface;
    uint64_t ticket = 0;
    uint16_t bytes = 0;
    uint8_t report_id = 0;
    uint8_t data[report_capacity]{};
};

// Externally serialized copied request ledger. Retiring a consumer drops queued
// requests, but a running request retains its slot until the controller finishes.
class Outputs {
public:
    bool submit(uint64_t owner, const Output&, uint64_t& ticket);
    bool take(unsigned first, unsigned end, Output&);
    bool complete(uint64_t ticket, long result);
    bool collect(uint64_t owner, uint64_t ticket, long& result);
    void retire(uint64_t owner);
    void withdraw(Handle, long result);

private:
    enum class State { free, queued, running, done };

    struct Slot {
        Output output;
        uint64_t owner = 0;
        long result = 0;
        State state = State::free;
    } slots_[16];

    uint64_t generation_ = 0;
};
}
