#include "keyboard.hpp"

namespace input::hid {
namespace {
struct Global {
    uint32_t page = 0, size = 0, count = 0;
    int32_t minimum = 0, maximum = 0;
    uint8_t id = 0;
};

struct Local {
    uint16_t usages[256]{};
    unsigned count = 0;
    uint32_t minimum = 0, maximum = 0;
    bool range = false, have_maximum = false;
};

int32_t signed_value(uint32_t value, unsigned bytes) {
    if (!bytes)
        return 0;
    const unsigned shift = 32 - bytes * 8;
    return int32_t(value << shift) >> shift;
}

uint32_t bits(const uint8_t* data, unsigned offset, unsigned size) {
    uint32_t value = 0;
    for (unsigned bit = 0; bit < size; ++bit)
        value |= uint32_t((data[(offset + bit) / 8] >> ((offset + bit) % 8)) & 1) << bit;
    return value;
}

bool same(const Keys& a, const Keys& b) {
    for (unsigned i = 0; i < 4; ++i)
        if (a.words[i] != b.words[i])
            return false;
    return true;
}
}

void Keyboard::reset() {
    for (auto& state : states_)
        state = {};
}

bool Keyboard::parse(const uint8_t* data, size_t bytes) {
    *this = {};
    if (!data || !bytes || bytes > 4096)
        return false;
    Global global, stack[4];
    Local local;
    unsigned saved = 0, collections = 0;
    for (size_t at = 0; at < bytes;) {
        const uint8_t prefix = data[at++];
        // Long items and delimiters are outside this bounded keyboard grammar.
        if (prefix == 0xfe)
            return false;
        const unsigned size = (prefix & 3) == 3 ? 4 : prefix & 3;
        const unsigned type = (prefix >> 2) & 3, tag = prefix >> 4;
        if (size > bytes - at)
            return false;
        uint32_t value = 0;
        for (unsigned i = 0; i < size; ++i)
            value |= uint32_t(data[at++]) << (i * 8);
        if (type == 1) {
            switch (tag) {
            case 0:
                global.page = value;
                break;
            case 1:
                global.minimum = signed_value(value, size);
                break;
            case 2:
                global.maximum = global.minimum < 0 ? signed_value(value, size) : int32_t(value);
                break;
            case 7:
                global.size = value;
                break;
            case 8:
                if (!value || value > 255 || input_bits_[0] || output_bits_[0])
                    return false;
                ids_ = true;
                global.id = value;
                break;
            case 9:
                global.count = value;
                break;
            case 10:
                if (size || saved == 4)
                    return false;
                stack[saved++] = global;
                break;
            case 11:
                if (size || !saved)
                    return false;
                global = stack[--saved];
                break;
            default:
                break; // Physical ranges/units do not change key bit layout.
            }
        } else if (type == 2) {
            if (tag == 10)
                return false;
            if (tag <= 2) {
                const uint32_t page = size == 4 ? value >> 16 : global.page;
                const uint32_t usage = value & 0xffff;
                if (page != global.page || usage > 255)
                    return false;
                if (tag == 0) {
                    if (local.count == 256)
                        return false;
                    local.usages[local.count++] = usage;
                } else if (tag == 1) {
                    local.minimum = usage;
                    local.range = true;
                } else {
                    local.maximum = usage;
                    local.have_maximum = true;
                }
            }
        } else if (type == 0) {
            if (tag == 10) {
                if (++collections > 16)
                    return false;
            } else if (tag == 12) {
                if (!collections || size)
                    return false;
                --collections;
            } else if (tag == 8) {
                if (!collections || !global.size || global.size > 32 || !global.count ||
                    global.count > 8192 || (ids_ && !global.id))
                    return false;
                auto& offset = input_bits_[global.id];
                const uint64_t end = uint64_t(offset) + uint64_t(global.size) * global.count;
                if (end > 8192 - (ids_ ? 8 : 0))
                    return false;
                if (global.page == 7 && !(value & 1)) {
                    if ((value & ~3u) || count_ == 32 || global.size > 16 || global.count > 256 ||
                        global.minimum != 0 || global.maximum < 0 || global.maximum > 255 ||
                        (local.range != local.have_maximum) ||
                        (local.range && (local.count || local.maximum < local.minimum)))
                        return false;
                    auto& field = fields_[count_++];
                    field.offset = offset;
                    field.count = global.count;
                    field.bits = global.size;
                    field.id = global.id;
                    field.variable = value & 2;
                    field.maximum = global.maximum;
                    const unsigned usage_count = local.range
                                                     ? local.maximum - local.minimum + 1
                                                     : local.count;
                    if (!usage_count)
                        return false;
                    for (unsigned i = 0; i < 256; ++i) {
                        // Some keyboards declare a wider logical selector range
                        // than their usage set. Accept declared keys, but retain
                        // an invalid sentinel for unmapped array selectors. Only
                        // variable fields repeat their last declared usage.
                        if (!field.variable && i >= usage_count)
                            field.usages[i] = 256;
                        else if (local.range)
                            field.usages[i] = local.minimum + (i <= local.maximum - local.minimum
                                                                   ? i
                                                                   : local.maximum - local.minimum);
                        else if (local.count)
                            field.usages[i] = local.usages[i < local.count ? i : local.count - 1];
                        else
                            return false;
                    }
                }
                offset = end;
            } else if (tag == 9) {
                if (!collections || !global.size || global.size > 32 || !global.count ||
                    global.count > 8192 || (ids_ && !global.id))
                    return false;
                auto& offset = output_bits_[global.id];
                const uint64_t end = uint64_t(offset) + uint64_t(global.size) * global.count;
                if (end > 8192 - (ids_ ? 8 : 0))
                    return false;
                if (!(value & 1)) {
                    if (global.page != 8 || value != 2 || global.size != 1 || global.count > 16 ||
                        global.minimum != 0 || global.maximum != 1 ||
                        (local.range != local.have_maximum) ||
                        (local.range && (local.count || local.maximum < local.minimum)))
                        opaque_output_[global.id] = true;
                    else
                        for (unsigned i = 0; i < global.count; ++i) {
                            const unsigned usage = local.range       ? local.minimum + i
                                                   : i < local.count ? local.usages[i]
                                                                     : 0;
                            // LED-page Generic Indicator (0x4b) is an on/off
                            // lamp without a lock meaning. Keep it off in the
                            // zero-initialized output; do not reinterpret it.
                            if (usage == 0x4b &&
                                (!local.range || usage <= local.maximum))
                                continue;
                            if (led_count_ == 16 || usage < 1 || usage > 5 ||
                                (local.range && usage > local.maximum)) {
                                opaque_output_[global.id] = true;
                                break;
                            }
                            leds_[led_count_++] = {uint16_t(offset + i), global.id, uint8_t(usage)};
                        }
                }
                offset = end;
            } else if (tag != 11)
                return false;
            local = {};
        } else
            return false;
    }
    valid_ = count_ && !collections && !saved;
    return valid_;
}

Result Keyboard::report(const uint8_t* data, size_t bytes, Keys& output) {
    if (!data || !bytes || !valid_)
        return Result::malformed;
    unsigned id = 0;
    if (ids_) {
        id = *data++;
        --bytes;
    }
    if (!input_bits_[id])
        return Result::unrelated;
    if (bytes != (input_bits_[id] + 7) / 8)
        return Result::malformed;
    Keys current;
    bool relevant = false;
    for (unsigned i = 0; i < count_; ++i) {
        const auto& field = fields_[i];
        if (field.id != id)
            continue;
        relevant = true;
        for (unsigned n = 0; n < field.count; ++n) {
            const auto value = bits(data, field.offset + n * field.bits, field.bits);
            if (!value)
                continue;
            if (field.variable) {
                if (value != 1)
                    return Result::malformed;
                current.set(field.usages[n]);
            } else {
                // Array values are indices into the declared usage set, not
                // universally raw usage IDs (the common boot layout is identity).
                if (value > field.maximum)
                    return Result::malformed;
                const auto usage = field.usages[value];
                if (usage >= 256)
                    return Result::malformed;
                if (usage >= 1 && usage <= 3)
                    return Result::rollover;
                current.set(usage);
            }
        }
    }
    if (!relevant)
        return Result::unrelated;
    Keys previous;
    for (const auto& state : states_)
        for (unsigned w = 0; w < 4; ++w)
            previous.words[w] |= state.words[w];
    states_[id] = current;
    output = {};
    for (const auto& state : states_)
        for (unsigned w = 0; w < 4; ++w)
            output.words[w] |= state.words[w];
    return same(previous, output) ? Result::unchanged : Result::changed;
}
}

namespace input::hid {
size_t Keyboard::leds(uint8_t id, uint8_t mask, uint8_t* output, size_t capacity) const {
    if (!valid_ || opaque_output_[id] || !output_bits_[id] || !output)
        return 0;
    const size_t bytes = (output_bits_[id] + 7) / 8 + (ids_ ? 1 : 0);
    if (bytes > capacity)
        return 0;
    bool found = false;
    for (size_t i = 0; i < bytes; ++i)
        output[i] = 0;
    if (ids_)
        output[0] = id;
    for (unsigned i = 0; i < led_count_; ++i) {
        const auto& led = leds_[i];
        if (led.id != id)
            continue;
        found = true;
        if (mask & (1u << (led.usage - 1)))
            output[(ids_ ? 1 : 0) + led.offset / 8] |= 1u << (led.offset % 8);
    }
    return found ? bytes : 0;
}
}
