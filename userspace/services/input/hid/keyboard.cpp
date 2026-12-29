// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "keyboard.hpp"
#include <stdlib.h>
#include <new>
#include <tunix/internal/hid_limits.hpp>

namespace input::hid {
namespace {
namespace limits = tunix::hid;

// Descriptor length bounds the number of main items. Grow only while parsing;
// interrupt reports and LED updates never allocate.
template <class T> bool reserve_next(T*& entries, size_t& capacity, size_t used) {
    if (used < capacity)
        return true;
    const size_t next = capacity ? 2 * capacity : 1;
    auto* storage = static_cast<T*>(realloc(entries, next * sizeof(T)));
    if (!storage)
        return false;
    entries = storage;
    capacity = next;
    return true;
}

struct Global {
    uint32_t page = 0, size = 0, count = 0;
    int32_t minimum = 0, maximum = 0;
    uint8_t id = 0;
};

struct Local {
    uint16_t* usages = nullptr;
    size_t capacity = 0;

    ~Local() {
        free(usages);
    }

    unsigned count = 0;
    uint32_t minimum = 0, maximum = 0;
    bool range = false, have_maximum = false;
};

// Consumer Control and Keyboard/Keypad have distinct usage spaces. Fold
// just the three audio keys into the standard keyboard IDs used by evdev.
unsigned audio_key(unsigned usage) {
    switch (usage) {
    case 0xe2:
        return 0x7f; // mute
    case 0xe9:
        return 0x80; // volume increment
    case 0xea:
        return 0x81; // volume decrement
    default:
        return 0;
    }
}

bool audio_controls(const Local& l) {
    if (l.range)
        return !l.count && l.have_maximum &&
               ((l.minimum <= 0xe2 && l.maximum >= 0xe2) ||
                (l.minimum <= 0xea && l.maximum >= 0xe9 && l.minimum <= l.maximum));
    if (!l.have_maximum)
        for (unsigned i = 0; i < l.count; ++i)
            if (audio_key(l.usages[i]))
                return true;
    return false;
}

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

int32_t add(int32_t a, int32_t b) {
    const auto value = int64_t(a) + b;
    return value > INT32_MAX ? INT32_MAX : value < INT32_MIN ? INT32_MIN : int32_t(value);
}

bool same(const Keys& a, const Keys& b) {
    for (unsigned i = 0; i < 4; ++i)
        if (a.words[i] != b.words[i])
            return false;
    return true;
}
}

void Keyboard::reset() {
    for (size_t i = 0; i < state_count_; ++i)
        states_[i] = {};
    combined_ = {};
    for (auto& state : pointer_buttons_)
        state = 0;
}

Keyboard::~Keyboard() {
    for (unsigned i = 0; i < count_; ++i)
        free(fields_[i].usages);
    free(fields_);
    free(leds_);
    free(states_);
    free(pointer_);
}

bool Keyboard::parse(const uint8_t* data, size_t bytes) {
    this->~Keyboard();
    new (this) Keyboard{};
    if (!data || !bytes || bytes > limits::descriptor_bytes)
        return false;
    Global global, stack[limits::global_stack];
    Local local;
    unsigned saved = 0, collections = 0, mouse = 0;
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
                if (size || saved == limits::global_stack)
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
                if (page != global.page || (page == 7 && usage > 255))
                    return false;
                if (tag == 0) {
                    if (!reserve_next(local.usages, local.capacity, local.count))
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
                ++collections; // One increment per item in the validated descriptor extent.
                if (!mouse && value == 1 && global.page == 1 && local.count == 1 &&
                    local.usages[0] == 2)
                    mouse = collections; // Generic Desktop Mouse application collection.
            } else if (tag == 12) {
                if (!collections || size)
                    return false;
                if (mouse == collections)
                    mouse = 0;
                --collections;
            } else if (tag == 8) {
                if (!collections || !global.size || global.size > limits::item_bits ||
                    !global.count || global.count > limits::item_count || (ids_ && !global.id))
                    return false;
                auto& offset = input_bits_[global.id];
                const uint64_t end = uint64_t(offset) + uint64_t(global.size) * global.count;
                if (end > limits::report_bits)
                    return false;
                // Ignore unsupported consumer axes on a composite interface.
                // Radios and absolute volume sliders are not momentary keys.
                const bool consumer = !mouse && global.page == 0x0c && (value == 0 || value == 2) &&
                                      global.size <= 16 && global.minimum == 0 &&
                                      global.maximum > 0 && global.maximum <= 0xffff &&
                                      (!(value & 2) || global.maximum == 1) &&
                                      audio_controls(local);
                if ((global.page == 7 && !(value & 1)) || consumer) {
                    if ((value & ~3u) || global.size > 16 || global.minimum != 0 ||
                        global.maximum < 0 || (!consumer && global.maximum > 255) ||
                        (local.range != local.have_maximum) ||
                        (local.range && (local.count || local.maximum < local.minimum)))
                        return false;
                    if (!reserve_next(fields_, field_capacity_, count_))
                        return false;
                    auto& field = *new (&fields_[count_++]) Field{};
                    field.offset = offset;
                    field.count = global.count;
                    field.bits = global.size;
                    field.id = global.id;
                    field.variable = value & 2;
                    field.consumer = consumer;
                    field.maximum = global.maximum;
                    const unsigned usage_count =
                        local.range ? local.maximum - local.minimum + 1 : local.count;
                    if (!usage_count)
                        return false;
                    field.usage_count = usage_count;
                    if (local.range) {
                        field.first_usage = local.minimum;
                    } else {
                        // Transfer the parsed list. Report handling never allocates.
                        field.usages = local.usages;
                        local.usages = nullptr;
                        local.capacity = 0;
                    }
                }
                if (mouse && (value == 2 || value == 6) && local.range == local.have_maximum &&
                    (!local.range || (!local.count && local.maximum >= local.minimum))) {
                    for (unsigned i = 0; i < global.count; ++i) {
                        const unsigned usage = local.range       ? local.minimum + i
                                               : i < local.count ? local.usages[i]
                                                                 : 0;
                        if (local.range && usage > local.maximum)
                            break;
                        const bool button = global.page == 9 && value == 2 && global.size == 1 &&
                                            global.minimum == 0 && global.maximum == 1 &&
                                            usage >= 1 && usage <= 8;
                        const bool axis = global.page == 1 && (usage == 0x30 || usage == 0x31) &&
                                          global.maximum > global.minimum;
                        const bool scroll = value == 6 && global.minimum < 0 && global.maximum > 0;
                        const bool wheel = scroll && global.page == 1 && usage == 0x38;
                        const bool pan = scroll && global.page == 0x0c && usage == 0x238;
                        if (!axis && !button && !wheel && !pan)
                            continue;
                        if (!reserve_next(pointer_, pointer_capacity_, pointer_count_))
                            return false;
                        const auto kind =
                            button  ? PointerUsage::button
                            : wheel ? PointerUsage::wheel
                            : pan   ? PointerUsage::pan
                            : usage == 0x30
                                ? (value == 6 ? PointerUsage::x : PointerUsage::absolute_x)
                                : (value == 6 ? PointerUsage::y : PointerUsage::absolute_y);
                        pointer_[pointer_count_++] = {offset + i * global.size,
                                                      global.minimum,
                                                      global.maximum,
                                                      kind,
                                                      uint8_t(global.size),
                                                      global.id,
                                                      uint8_t(button ? usage - 1 : 0)};
                    }
                }
                offset = end;
            } else if (tag == 9) {
                if (!collections || !global.size || global.size > limits::item_bits ||
                    !global.count || global.count > limits::item_count || (ids_ && !global.id))
                    return false;
                auto& offset = output_bits_[global.id];
                const uint64_t end = uint64_t(offset) + uint64_t(global.size) * global.count;
                if (end > limits::report_bits)
                    return false;
                if (!(value & 1)) {
                    if (global.page != 8 || value != 2 || global.size != 1 || global.minimum != 0 ||
                        global.maximum != 1 || (local.range != local.have_maximum) ||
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
                            if (usage == 0x4b && (!local.range || usage <= local.maximum))
                                continue;
                            if (usage < 1 || usage > 5 || (local.range && usage > local.maximum)) {
                                opaque_output_[global.id] = true;
                                break;
                            }
                            if (!reserve_next(leds_, led_capacity_, led_count_))
                                return false;
                            new (&leds_[led_count_++]) Led{offset + i, global.id, uint8_t(usage)};
                        }
                }
                offset = end;
            } else if (tag != 11)
                return false;
            // Local items expire at each main item. Reuse their scratch allocation.
            local.count = local.minimum = local.maximum = 0;
            local.range = local.have_maximum = false;
        } else
            return false;
    }
    if ((!count_ && !pointer_count_) || collections || saved)
        return false;
    // A descriptor either uses ID zero alone or nonzero IDs throughout.
    // Thus one-based indices fit in the byte table even with every ID in use.
    for (unsigned i = 0; i < count_; ++i) {
        auto& slot = state_index_[fields_[i].id];
        if (slot)
            continue;
        if (!reserve_next(states_, state_capacity_, state_count_))
            return false;
        new (&states_[state_count_++]) Keys{};
        slot = state_count_;
    }
    valid_ = true;
    return true;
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
            unsigned usage;
            if (field.variable) {
                if (value != 1)
                    return Result::malformed;
                // HID repeats the last usage for extra variable elements.
                usage = field.usage(n < field.usage_count ? n : field.usage_count - 1);
            } else {
                // Array values are indices into the declared usage set, not
                // universally raw usage IDs (the common boot layout is identity).
                if (value > field.maximum || value >= field.usage_count)
                    return Result::malformed;
                usage = field.usage(value);
                if (!field.consumer && usage >= 1 && usage <= 3)
                    return Result::rollover;
            }
            if (field.consumer)
                usage = audio_key(usage);
            if (usage)
                current.set(usage);
        }
    }
    if (!relevant)
        return Result::unrelated;
    auto& state = states_[state_index_[id] - 1];
    if (same(state, current)) {
        output = combined_;
        return Result::unchanged;
    }
    state = current;
    const auto previous = combined_;
    output = {};
    for (size_t i = 0; i < state_count_; ++i)
        for (unsigned w = 0; w < 4; ++w)
            output.words[w] |= states_[i].words[w];
    combined_ = output;
    return same(previous, output) ? Result::unchanged : Result::changed;
}

Result Keyboard::pointer(const uint8_t* data, size_t bytes, PointerReport& output) {
    if (!data || !bytes || !valid_)
        return Result::malformed;
    const unsigned id = ids_ ? *data++ : 0;
    bytes -= ids_;
    if (!input_bits_[id])
        return Result::unrelated;
    if (bytes != (input_bits_[id] + 7) / 8)
        return Result::malformed;
    PointerReport next;
    bool relevant = false;
    for (size_t i = 0; i < pointer_count_; ++i) {
        const auto& field = pointer_[i];
        if (field.id != id)
            continue;
        relevant = true;
        const auto raw = bits(data, field.offset, field.bits);
        const unsigned shift = 32 - field.bits;
        const auto value = field.minimum < 0 ? int32_t(raw << shift) >> shift : int32_t(raw);
        if (value < field.minimum || value > field.maximum)
            return Result::malformed;
        switch (field.usage) {
        case PointerUsage::x:
            next.x = add(next.x, value);
            break;
        case PointerUsage::y:
            next.y = add(next.y, value);
            break;
        case PointerUsage::wheel:
            next.wheel = add(next.wheel, value);
            break;
        case PointerUsage::pan:
            next.pan = add(next.pan, value);
            break;
        case PointerUsage::button:
            if (value)
                next.buttons |= 1u << field.button;
            break;
        case PointerUsage::absolute_x:
        case PointerUsage::absolute_y: {
            // Scale without ever narrowing a signed range or multiplying in 32 bits.
            const auto range = int64_t(field.maximum) - field.minimum;
            const auto position = (int64_t(value) - field.minimum) * INT32_MAX / range;
            (field.usage == PointerUsage::absolute_x ? next.absolute_x : next.absolute_y) =
                position;
            break;
        }
        }
    }
    if (!relevant)
        return Result::unrelated;
    pointer_buttons_[id] = next.buttons;
    for (const auto buttons : pointer_buttons_)
        next.buttons |= buttons;
    output = next;
    return Result::changed;
}
}

namespace input::hid {
size_t Keyboard::leds_size(uint8_t id) const {
    if (!valid_ || opaque_output_[id] || !output_bits_[id])
        return 0;
    for (unsigned i = 0; i < led_count_; ++i)
        if (leds_[i].id == id)
            return (output_bits_[id] + 7) / 8 + (ids_ ? 1 : 0);
    return 0;
}

size_t Keyboard::leds(uint8_t id, uint8_t mask, uint8_t* output, size_t capacity) const {
    const auto bytes = leds_size(id);
    if (!output || !bytes || bytes > capacity)
        return 0;
    for (size_t i = 0; i < bytes; ++i)
        output[i] = 0;
    if (ids_)
        output[0] = id;
    for (unsigned i = 0; i < led_count_; ++i) {
        const auto& led = leds_[i];
        if (led.id != id)
            continue;
        if (mask & (1u << (led.usage - 1)))
            output[(ids_ ? 1 : 0) + led.offset / 8] |= 1u << (led.offset % 8);
    }
    return bytes;
}
}
