// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "virgl_layout.hpp"

namespace tunix::display::virtio {
/** Only a sampler view may reference an immutable presentation leaf.
 * All other resource fields must resolve to the submitting context's storage.
 * Object handles (including shader and surface IDs) stay local to virglrenderer. */
enum class VirglUse {
    sample,
    surface,
    vertex,
    index,
    uniform,
    indirect,
    streamout,
    query,
    storage,
    image,
    copy_source,
    copy_target,
    clear
};

/// Compute shaders encode local memory size in place of stream-output count.
inline unsigned shader_header(const uint32_t* words) {
    const unsigned outputs = words[2] == VIRGL_SHADER_COMPUTE ? 0u : words[5];
    return VIRGL_OBJ_SHADER_HDR_SIZE(outputs);
}

/** Validate a snapshot and rewrite every device resource operand exactly once.
 * Do not forward unrecognized packets. In particular, creating blobs, attaching
 * guest RAM, video and debug controls belong to separate transport operations.
 * The caller discards the entire snapshot on any error. On failure, invalid
 * points to the offending command header in that private snapshot. */
template <class Resolve>
bool translate_virgl(uint32_t* words, size_t count, Resolve resolve,
                     const uint32_t** invalid = nullptr) {
    while (count) {
        if (invalid)
            *invalid = words;
        const unsigned opcode = words[0] & 255;
        const unsigned object = (words[0] >> 8) & 255;
        const unsigned length = words[0] >> 16;
        if (length >= count ||
            (object && opcode != VIRGL_CCMD_CREATE_OBJECT && opcode != VIRGL_CCMD_BIND_OBJECT &&
             opcode != VIRGL_CCMD_DESTROY_OBJECT))
            return false;

        auto resource = [&](unsigned offset, VirglUse use, bool nullable = false,
                            uint32_t format = 0) {
            return offset <= length &&
                   (words[offset] ? resolve(words[offset], use, format) : nullable);
        };
        // Each binding tuple ends with a resource ID. A zero ID unbinds it.
        auto table = [&](unsigned prefix, unsigned fields, VirglUse use) {
            if (length < prefix || (length - prefix) % fields)
                return false;
            for (unsigned i = prefix + fields; i <= length; i += fields)
                if (!resource(i, use, true))
                    return false;
            return true;
        };
        bool valid = false;
        switch (opcode) {
        case VIRGL_CCMD_NOP:
            valid = !length;
            break;
        case VIRGL_CCMD_CREATE_OBJECT:
            if (!length || !words[1])
                return false;
            switch (object) {
            case VIRGL_OBJECT_BLEND:
                valid = length == VIRGL_OBJ_BLEND_SIZE;
                break;
            case VIRGL_OBJECT_RASTERIZER:
                valid = length == VIRGL_OBJ_RS_SIZE;
                break;
            case VIRGL_OBJECT_DSA:
                valid = length == VIRGL_OBJ_DSA_SIZE;
                break;
            case VIRGL_OBJECT_SHADER:
                // VirglState checks continuation offsets and final terminator
                // against the charged initial record, including across submits.
                valid = length > 5 && words[2] <= VIRGL_SHADER_COMPUTE && words[3] && words[4] &&
                        (words[2] == VIRGL_SHADER_COMPUTE || words[5] <= length / 2) &&
                        length > shader_header(words);
                break;
            case VIRGL_OBJECT_VERTEX_ELEMENTS:
                valid = (length - 1) % 4 == 0;
                break;
            case VIRGL_OBJECT_SAMPLER_VIEW:
                valid = length == VIRGL_OBJ_SAMPLER_VIEW_SIZE &&
                        resource(2, VirglUse::sample, false, words[3] & 0xffffff);
                break;
            case VIRGL_OBJECT_SAMPLER_STATE:
                valid = length == VIRGL_OBJ_SAMPLER_STATE_SIZE;
                break;
            case VIRGL_OBJECT_SURFACE:
            case VIRGL_OBJECT_MSAA_SURFACE:
                valid = length == (object == VIRGL_OBJECT_SURFACE ? VIRGL_OBJ_SURFACE_SIZE
                                                                  : VIRGL_OBJ_MSAA_SURFACE_SIZE) &&
                        resource(2, VirglUse::surface, false, words[3]);
                break;
            case VIRGL_OBJECT_QUERY:
                valid = length == VIRGL_OBJ_QUERY_SIZE && !words[3] &&
                        resource(VIRGL_OBJ_QUERY_RES_HANDLE, VirglUse::query);
                break;
            case VIRGL_OBJECT_STREAMOUT_TARGET:
                valid = length == VIRGL_OBJ_STREAMOUT_SIZE &&
                        resource(VIRGL_OBJ_STREAMOUT_RES_HANDLE, VirglUse::streamout);
                break;
            }
            break;
        case VIRGL_CCMD_BIND_OBJECT:
        case VIRGL_CCMD_DESTROY_OBJECT:
            valid = length == 1 && object && object < VIRGL_MAX_OBJECTS;
            break;
        case VIRGL_CCMD_SET_VIEWPORT_STATE:
            valid = length && (length - 1) % 6 == 0;
            break;
        case VIRGL_CCMD_SET_FRAMEBUFFER_STATE:
            valid = length >= 2 && words[1] == length - 2 && words[1] <= VIRGL_MAX_COLOR_BUFS;
            break;
        case VIRGL_CCMD_SET_VERTEX_BUFFERS:
            valid = table(0, 3, VirglUse::vertex);
            break;
        case VIRGL_CCMD_CLEAR:
            valid = length == VIRGL_OBJ_CLEAR_SIZE;
            break;
        case VIRGL_CCMD_DRAW_VBO:
            valid = length == VIRGL_DRAW_VBO_SIZE || length == VIRGL_DRAW_VBO_SIZE_TESS ||
                    (length == VIRGL_DRAW_VBO_SIZE_INDIRECT &&
                     resource(VIRGL_DRAW_VBO_INDIRECT_HANDLE, VirglUse::indirect) &&
                     resource(VIRGL_DRAW_VBO_INDIRECT_DRAW_COUNT_HANDLE, VirglUse::indirect, true));
            break;
        case VIRGL_CCMD_SET_SAMPLER_VIEWS:
        case VIRGL_CCMD_BIND_SAMPLER_STATES:
        case VIRGL_CCMD_SET_CONSTANT_BUFFER:
            valid = length >= 2 && words[1] <= VIRGL_SHADER_COMPUTE;
            break;
        case VIRGL_CCMD_SET_INDEX_BUFFER:
            valid = (length == 1 || length == 3) && resource(1, VirglUse::index, true);
            break;
        case VIRGL_CCMD_SET_STENCIL_REF:
        case VIRGL_CCMD_SET_SAMPLE_MASK:
        case VIRGL_CCMD_BEGIN_QUERY:
        case VIRGL_CCMD_END_QUERY:
        case VIRGL_CCMD_SET_MIN_SAMPLES:
        case VIRGL_CCMD_MEMORY_BARRIER:
        case VIRGL_CCMD_TEXTURE_BARRIER:
            valid = length == 1;
            break;
        case VIRGL_CCMD_SET_BLEND_COLOR:
            valid = length == 4;
            break;
        case VIRGL_CCMD_SET_SCISSOR_STATE:
            valid = length && (length - 1) % 2 == 0;
            break;
        case VIRGL_CCMD_BLIT:
            valid = length == VIRGL_CMD_BLIT_SIZE &&
                    resource(VIRGL_CMD_BLIT_DST_RES_HANDLE, VirglUse::copy_target) &&
                    resource(VIRGL_CMD_BLIT_SRC_RES_HANDLE, VirglUse::copy_source);
            break;
        case VIRGL_CCMD_RESOURCE_COPY_REGION:
            valid = length == VIRGL_CMD_RESOURCE_COPY_REGION_SIZE &&
                    resource(1, VirglUse::copy_target) && resource(6, VirglUse::copy_source);
            break;
        case VIRGL_CCMD_GET_QUERY_RESULT:
            valid = length == VIRGL_QUERY_RESULT_SIZE;
            break;
        case VIRGL_CCMD_SET_POLYGON_STIPPLE:
        case VIRGL_CCMD_SET_CLIP_STATE:
            valid = length == 32;
            break;
        case VIRGL_CCMD_SET_STREAMOUT_TARGETS:
            valid = length >= 1;
            break;
        case VIRGL_CCMD_SET_RENDER_CONDITION:
            valid = length == VIRGL_RENDER_CONDITION_SIZE;
            break;
        case VIRGL_CCMD_SET_UNIFORM_BUFFER:
            valid = length == VIRGL_SET_UNIFORM_BUFFER_SIZE && words[1] <= VIRGL_SHADER_COMPUTE &&
                    resource(5, VirglUse::uniform, true);
            break;
        case VIRGL_CCMD_SET_SUB_CTX:
        case VIRGL_CCMD_CREATE_SUB_CTX:
        case VIRGL_CCMD_DESTROY_SUB_CTX:
            valid = length == 1 && (opcode == VIRGL_CCMD_SET_SUB_CTX || words[1]);
            break;
        case VIRGL_CCMD_BIND_SHADER:
            valid = length == VIRGL_BIND_SHADER_SIZE && words[2] <= VIRGL_SHADER_COMPUTE;
            break;
        case VIRGL_CCMD_SET_TESS_STATE:
            valid = length == 6;
            break;
        case VIRGL_CCMD_SET_SHADER_BUFFERS:
        case VIRGL_CCMD_SET_SHADER_IMAGES:
            valid = length >= 2 && words[1] <= VIRGL_SHADER_COMPUTE &&
                    (opcode == VIRGL_CCMD_SET_SHADER_BUFFERS
                         ? table(2, VIRGL_SET_SHADER_BUFFER_ELEMENT_SIZE, VirglUse::storage)
                         : table(2, VIRGL_SET_SHADER_IMAGE_ELEMENT_SIZE, VirglUse::image));
            break;
        case VIRGL_CCMD_LAUNCH_GRID:
            valid = length == VIRGL_LAUNCH_GRID_SIZE &&
                    resource(VIRGL_LAUNCH_INDIRECT_HANDLE, VirglUse::indirect, true);
            break;
        case VIRGL_CCMD_SET_FRAMEBUFFER_STATE_NO_ATTACH:
            valid = length == VIRGL_SET_FRAMEBUFFER_STATE_NO_ATTACH_SIZE;
            break;
        case VIRGL_CCMD_SET_ATOMIC_BUFFERS:
            valid = table(1, VIRGL_SET_ATOMIC_BUFFER_ELEMENT_SIZE, VirglUse::storage);
            break;
        case VIRGL_CCMD_GET_QUERY_RESULT_QBO:
            valid = length == VIRGL_QUERY_RESULT_QBO_SIZE &&
                    resource(VIRGL_QUERY_RESULT_QBO_QBO_HANDLE, VirglUse::storage);
            break;
        case VIRGL_CCMD_CLEAR_TEXTURE:
            valid = length == VIRGL_CLEAR_TEXTURE_SIZE && resource(1, VirglUse::clear);
            break;
        case VIRGL_CCMD_LINK_SHADER:
            valid = length == VIRGL_LINK_SHADER_SIZE;
            break;
        case VIRGL_CCMD_CLEAR_SURFACE:
            valid = length == VIRGL_CLEAR_SURFACE_SIZE;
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
