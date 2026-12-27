// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

#include <stddef.h>
#include <stdint.h>

namespace tunix::display::virtio {
/** Walk the pinned VirGL v2 wire format in a private snapshot. A resolver
 * replaces a lane-local name with a host resource ID. Object-local state
 * uses the renderer's private context namespace. Device-global operations
 * and command-buffer transfers are outside this profile. */
enum class VirglUse { sample, surface, vertex, index, uniform };

// VirGL wire IDs from Mesa's virtio-gpu/virgl_hw.h, not Gallium's local
// enum values. An unused alpha byte and sRGB encoding both preserve the
// physical row pitch. Keep the actual format for surface views and blits.
// The provider still has to accept the requested resource and binds.
constexpr unsigned virgl_color_bytes(unsigned format) {
    switch (format) {
    case 9:  // L8_UNORM
    case 10: // A8_UNORM
    case 64:
        return 1; // R8_UNORM
    case 12:      // L8A8_UNORM
    case 65:
        return 2; // R8G8_UNORM
    case 1:       // B8G8R8A8_UNORM
    case 2:       // B8G8R8X8_UNORM
    case 67:      // R8G8B8A8_UNORM
    case 134:     // R8G8B8X8_UNORM
    case 100:     // B8G8R8A8_SRGB
    case 101:     // B8G8R8X8_SRGB
    case 104:     // R8G8B8A8_SRGB
    case 230:     // R8G8B8X8_SRGB
        return 4;
    default:
        return 0;
    }
}

// VirGL's wire formats for depth, stencil and packed depth/stencil.
// These resources are private framebuffer attachments.
constexpr unsigned virgl_depth_bytes(unsigned format) {
    switch (format) {
    case 16:
        return 2; // Z16_UNORM
    case 17:      // Z32_UNORM
    case 18:      // Z32_FLOAT
    case 19:      // Z24_UNORM_S8_UINT
    case 20:      // S8_UINT_Z24_UNORM
    case 21:      // Z24X8_UNORM
    case 22:
        return 4; // X8Z24_UNORM
    case 23:
        return 1; // S8_UINT
    default:
        return 0;
    }
}

template <class Resolve>
bool translate_virgl(uint32_t* words, size_t count, Resolve resolve, uint32_t* invalid = nullptr) {
    while (count) {
        if (invalid)
            *invalid = words[0];
        const unsigned opcode = words[0] & 255;
        const unsigned object = (words[0] >> 8) & 255;
        const unsigned length = words[0] >> 16;
        if (length >= count || (opcode != 1 && opcode != 2 && opcode != 3 && object))
            return false;

        auto resource = [&](unsigned offset, VirglUse use, bool nullable = false,
                            uint32_t format = 0) {
            return words[offset] ? resolve(words[offset], use, format) : nullable;
        };

        bool valid = false;
        switch (opcode) {
        case 0: // NOP
            valid = length == 0;
            break;
        case 1: // CREATE_OBJECT
            if (!length || !words[1])
                return false;
            switch (object) {
            case 1:
                valid = length == 11;
                break; // Blend
            case 2:
                valid = length == 9;
                break; // Rasterizer
            case 3:
                valid = length == 5;
                break; // Depth/stencil/alpha
            case 4:    // Single-record vertex/fragment shader, no stream outputs.
                valid = length > 5 && words[2] <= 1 && !words[5] && words[3] &&
                        words[3] <= (length - 5) * 4 && words[4] &&
                        reinterpret_cast<const char*>(words + 6)[words[3] - 1] == '\0';
                break;
            case 5:
                valid = (length - 1) % 4 == 0;
                break; // Vertex elements
            case 6:    // Sampler view
                valid = length == 6 && !words[4] && !words[5] && resource(2, VirglUse::sample);
                break;
            case 7:
                valid = length == 9;
                break; // Sampler state
            case 8:    // Surface
                valid = length == 5 && !words[4] && !words[5] &&
                        resource(2, VirglUse::surface, false, words[3]);
                break;
            }
            break;
        case 2: // BIND_OBJECT
        case 3: // DESTROY_OBJECT
            valid = length == 1 && object >= 1 && object <= 8;
            break;
        case 4: // SET_VIEWPORT_STATE
            valid = length && (length - 1) % 6 == 0;
            break;
        case 5: // SET_FRAMEBUFFER_STATE
            valid = length >= 2 && words[1] == length - 2;
            break;
        case 6: // SET_VERTEX_BUFFERS
            valid = length % 3 == 0;
            for (unsigned i = 3; valid && i <= length; i += 3)
                valid = resource(i, VirglUse::vertex, true);
            break;
        case 7:
            valid = length == 8;
            break; // CLEAR
        case 8:    // DRAW_VBO (direct only, no stream-output count)
            valid = length == 12 && !words[12];
            break;
        case 10: // SET_SAMPLER_VIEWS
        case 18: // BIND_SAMPLER_STATES
        case 12: // SET_CONSTANT_BUFFER
            valid = length >= 2 && words[1] < 6;
            // Gallium clears state for inactive stages during destruction.
            if (valid && words[1] > 1)
                for (unsigned i = 3; valid && i <= length; ++i)
                    valid = !words[i];
            break;
        case 11: // SET_INDEX_BUFFER
            valid = (length == 1 || length == 3) && resource(1, VirglUse::index, true);
            break;
        case 13:
            valid = length == 1;
            break; // SET_STENCIL_REF
        case 14:
            valid = length == 4;
            break; // SET_BLEND_COLOR
        case 15:
            valid = length && (length - 1) % 2 == 0;
            break; // SET_SCISSOR_STATE
        case 22:   // SET_POLYGON_STIPPLE
            valid = length == 32;
            break;
        case 24:
            valid = length == 1;
            break; // SET_SAMPLE_MASK
        case 27:   // SET_UNIFORM_BUFFER
            valid = length == 5 && words[1] <= 1 && resource(5, VirglUse::uniform, true);
            break;
        case 28: // SET_SUB_CTX
        case 29: // CREATE_SUB_CTX
        case 30: // DESTROY_SUB_CTX
            valid = length == 1 && (opcode == 28 || words[1]);
            break;
        case 31: // BIND_SHADER
            valid = length == 2 && words[2] < 6 && (words[2] <= 1 || !words[1]);
            break;
        case 32: // SET_TESS_STATE (defaults emitted without tess shaders)
            valid = length == 6;
            break;
        case 34: // Gallium emits all-null storage bindings on teardown.
        case 35: // Disallow raw shader storage and images for this profile.
            valid = length >= 2 && words[1] < 6;
            if (valid) {
                const unsigned fields = opcode == 34 ? 3 : 5;
                valid = (length - 2) % fields == 0;
                for (unsigned i = 2 + fields; valid && i <= length; i += fields)
                    valid = !words[i];
            }
            break;
        case 40: // All-null atomic-buffer table during GL state emission.
            valid = length && (length - 1) % 3 == 0;
            for (unsigned i = 4; valid && i <= length; i += 3)
                valid = !words[i];
            break;
        case 52: // LINK_SHADER
            valid = length == 6 && !(words[3] | words[4] | words[5] | words[6]);
            break;
        }
        if (!valid)
            return false;
        words += length + 1;
        count -= length + 1;
    }
    return true;
}
}
