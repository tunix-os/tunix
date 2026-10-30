#include <kernel/usb/outputs.hpp>

namespace kernel::usb::runtime {
bool Outputs::submit(uint64_t owner, const Output& request, uint64_t& ticket) {
    ticket = 0;
    if (!owner || !request.bytes || request.bytes > report_capacity || generation_ == UINT64_MAX)
        return false;
    for (auto& slot : slots_) {
        if (slot.state != State::free)
            continue;
        slot.output = request;
        slot.output.ticket = ticket = ++generation_;
        slot.owner = owner;
        slot.state = State::queued;
        return true;
    }
    return false;
}

bool Outputs::take(unsigned first, unsigned end, Output& output) {
    for (auto& slot : slots_) {
        if (slot.state != State::queued || slot.output.interface.index < first ||
            slot.output.interface.index >= end)
            continue;
        slot.state = State::running;
        output = slot.output;
        return true;
    }
    return false;
}

bool Outputs::complete(uint64_t ticket, long result) {
    for (auto& slot : slots_) {
        if (slot.state != State::running || slot.output.ticket != ticket)
            continue;
        slot.result = result;
        slot.state = slot.owner ? State::done : State::free;
        return true;
    }
    return false;
}

bool Outputs::collect(uint64_t owner, uint64_t ticket, long& result) {
    for (auto& slot : slots_) {
        if (!owner || slot.owner != owner || slot.output.ticket != ticket ||
            slot.state != State::done)
            continue;
        result = slot.result;
        slot.state = State::free;
        return true;
    }
    return false;
}

void Outputs::retire(uint64_t owner) {
    for (auto& slot : slots_) {
        if (!owner || slot.owner != owner)
            continue;
        slot.owner = 0;
        if (slot.state != State::running)
            slot.state = State::free;
    }
}

void Outputs::withdraw(Handle handle, long result) {
    for (auto& slot : slots_) {
        if (slot.state != State::queued || slot.output.interface.index != handle.index ||
            slot.output.interface.generation != handle.generation)
            continue;
        slot.result = result;
        slot.state = State::done;
    }
}

}
