// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
#pragma once

#include "nvn/nvn_vk_program_result.h"
#include "nvn_backend.h"
#include "nvn_fmt_info.h"
#include "nvk_gfx_canon_recipe.h"
#include <stdlib.h>
#include <string.h>

enum { CANON_IO_LOCATIONS = 64 };
enum { CANON_F32 = 1, CANON_U32, CANON_I32 };
enum {
    C_IO_ENTRY = 1, C_IO_LOC = 2, C_IO_FLAT = 4, C_IO_UNSUPPORTED = 8,
    C_IO_BUILTIN = 16, C_IO_POSITION = 32, C_IO_STRUCT = 64,
};
struct canon_io_node {
    uint32_t type, location, storage, components, members, builtin_members;
    uint16_t flags;
    uint8_t scalar;
};
struct canon_io_slot { uint8_t scalar, components, flat; };
struct canon_io {
    struct canon_io_slot in[CANON_IO_LOCATIONS], out[CANON_IO_LOCATIONS];
    int position;
};

static void canon_builtin(struct canon_io_node *n, uint32_t builtin) {
    switch (builtin) {
    case 0: n->flags |= C_IO_POSITION; break;                  // Position
    case 22: break;                                         // FragDepth
    case 1: case 3: case 4:                                   // PointSize, ClipDistance, CullDistance
    case 5: case 6: case 7:                                   // VertexId, InstanceId, PrimitiveId
    case 16: case 41: break;                                 // PointCoord, SubgroupLocalInvocationId
    case 15: case 17: case 23:                                // FragCoord, FrontFacing, HelperInvocation
    case 42: case 43: case 4424: case 4425: case 4426: break;   // VertexIndex, InstanceIndex, draw parameters
    default: n->flags |= C_IO_UNSUPPORTED; break;
    }
}

// Only the entry-point interface is inspected. Unknown shapes or decorations
// are rejected here, before either a shader module or a graphics pipeline is made.
static int canon_spirv_io(const struct fd_stage *stage, uint32_t model, struct canon_io *out) {
    enum {
        OP_ENTRY = 15, OP_FLOAT = 22, OP_INT = 21, OP_VECTOR = 23,
        OP_STRUCT = 30, OP_POINTER = 32, OP_VARIABLE = 59,
        OP_DECORATE = 71, OP_MEMBER_DECORATE = 72,
        DEC_BUILTIN = 11, DEC_FLAT = 14, DEC_PATCH = 15, DEC_STREAM = 29,
        DEC_LOCATION = 30, DEC_COMPONENT = 31, DEC_INDEX = 32,
    };
    if (!stage->spirv || stage->spirv_bytes < 20 || stage->spirv_bytes % 4) return 0;
    const uint32_t *w = (const uint32_t *)stage->spirv;
    const uint32_t bound = w[3];
    const size_t words = stage->spirv_bytes / 4;
    if (w[0] != 0x07230203u || !bound || bound > (1u << 20)) return 0;
    struct canon_io_node *nodes = calloc(bound, sizeof *nodes);
    if (!nodes) return 0;
    int entry = 0, ok = 0;
    for (size_t at = 5; at < words;) {
        const uint32_t *q = w + at;
        const uint32_t count = q[0] >> 16, op = q[0] & 0xffff;
        if (!count || count > words - at) goto done;
        at += count;
        if (op == OP_ENTRY) {
            // One entry named main. Its NUL occupies the next SPIR-V word.
            if (entry || count < 5 || q[1] != model || q[3] != 0x6e69616du || q[4]) goto done;
            entry = 1;
            for (uint32_t i = 5; i < count; ++i) {
                if (!q[i] || q[i] >= bound) goto done;
                nodes[q[i]].flags |= C_IO_ENTRY;
            }
        } else if (op == OP_DECORATE && count >= 3 && q[1] < bound) {
            struct canon_io_node *n = &nodes[q[1]];
            if (q[2] == DEC_BUILTIN && count == 4) {
                n->flags |= C_IO_BUILTIN;
                canon_builtin(n, q[3]);
            } else if (q[2] == DEC_LOCATION && count == 4) {
                n->flags |= C_IO_LOC;
                n->location = q[3];
            } else if (q[2] == DEC_FLAT) n->flags |= C_IO_FLAT;
            else if (q[2] == DEC_PATCH || q[2] == DEC_STREAM ||
                     ((q[2] == DEC_COMPONENT || q[2] == DEC_INDEX) && (count != 4 || q[3])))
                n->flags |= C_IO_UNSUPPORTED;
        } else if (op == OP_MEMBER_DECORATE && count >= 4 && q[1] < bound) {
            if (q[3] == DEC_BUILTIN && count == 5) {
                ++nodes[q[1]].builtin_members;
                canon_builtin(&nodes[q[1]], q[4]);
            } else if (q[3] == DEC_LOCATION || q[3] == DEC_COMPONENT || q[3] == DEC_INDEX) {
                nodes[q[1]].flags |= C_IO_UNSUPPORTED;
            }
        } else if ((op == OP_FLOAT || op == OP_INT) && count == (op == OP_FLOAT ? 3u : 4u) && q[1] < bound) {
            if (q[2] == 32) nodes[q[1]].scalar = op == OP_FLOAT ? CANON_F32 : q[3] ? CANON_I32 : CANON_U32;
        } else if ((op == OP_VECTOR || op == OP_POINTER) && count == 4 && q[1] < bound) {
            nodes[q[1]].type = op == OP_VECTOR ? q[2] : q[3];
            if (op == OP_VECTOR) nodes[q[1]].components = q[3];
        } else if (op == OP_STRUCT && count >= 2 && q[1] < bound) {
            nodes[q[1]].flags |= C_IO_STRUCT;
            nodes[q[1]].members = count - 2;
        } else if (op == OP_VARIABLE && count >= 4 && q[1] < bound && q[2] < bound) {
            nodes[q[2]].type = q[1];
            nodes[q[2]].storage = q[3];
        }
    }
    if (!entry) goto done;
    for (uint32_t id = 1; id < bound; ++id) {
        const struct canon_io_node *n = &nodes[id];
        if (!(n->flags & C_IO_ENTRY) || (n->storage != 1 && n->storage != 3)) continue;
        if (!n->type || n->type >= bound) goto done;
        const uint32_t tid = nodes[n->type].type;
        if (!tid || tid >= bound) goto done;
        const struct canon_io_node *t = &nodes[tid];
        const unsigned flags = n->flags | t->flags;
        if (flags & C_IO_UNSUPPORTED) goto done;
        if ((n->flags & C_IO_BUILTIN) || (t->members && t->members == t->builtin_members)) {
            if (n->storage == 3) {
                out->position |= (flags & C_IO_POSITION) != 0;
            }
            continue;
        }
        if (!(n->flags & C_IO_LOC) || n->location >= CANON_IO_LOCATIONS || (t->flags & C_IO_STRUCT)) goto done;
        const unsigned nc = t->components ? t->components : 1;
        uint8_t scalar = t->scalar;
        if (t->components && t->type < bound) scalar = nodes[t->type].scalar;
        if (!scalar || nc > 4) goto done;
        struct canon_io_slot *slot = (n->storage == 1 ? out->in : out->out) + n->location;
        if (slot->scalar) goto done;
        *slot = (struct canon_io_slot){scalar, nc, (n->flags & C_IO_FLAT) != 0};
    }
    ok = 1;
done:
    free(nodes);
    return ok;
}

static unsigned canon_color_type(uint32_t fmt) {
    nvn_fmt_info info;
    if (!nvn_fmt_info_of(fmt, &info)) return 0;
    if (info.kind == NVN_FMT_UINT) return CANON_U32;
    if (info.kind == NVN_FMT_SINT) return CANON_I32;
    return CANON_F32;
}

static int canon_apply_hint(nvn_gpu_pipe_desc *d, const struct canon_recipe_hint *hint,
                            uint32_t color_out_mask) {
    for (unsigned i = 0; i < 8; ++i) {
        if (hint->cfmt[i] && (color_out_mask >> (i * 4) & 15u) &&
            canon_color_type(d->cfmt[i]) != canon_color_type(hint->cfmt[i])) return 0;
        d->cfmt[i] = hint->cfmt[i];
        d->lmap[i] = hint->cfmt[i] ? i : 0;
    }
    d->dfmt = hint->dfmt;
    d->sfmt = hint->sfmt;
    d->ds.dt = d->ds.dw = d->dfmt != 0;
    d->color.blend_en = hint->blend_en;
    d->chmask.mask = hint->chmask;
    memcpy(d->blend, hint->blend, sizeof d->blend);
    d->stream[0] = (vs_st){0};
    d->stream[1] = (vs_st){.divisor = 1};
    for (unsigned i = 0; i < 16; ++i) {
        if (!d->attr[i].fmt) continue;
        nvn_fmt_info info;
        if (!nvn_fmt_info_of(d->attr[i].fmt, &info)) return 0;
        const unsigned stream = (hint->inst_locs >> i) & 1;
        d->attr[i].stream = stream;
        d->attr[i].offset = d->stream[stream].stride;
        d->stream[stream].stride += info.bytes;
    }
    return 1;
}

static int canon_make_desc(const struct fd_program *fp, nvn_gpu_pipe_desc *d,
                           const struct canon_recipe_hint *hint) {
    struct canon_io vs = {0}, fs = {0};
    if (!canon_spirv_io(&fp->stage[0], 0, &vs) || !canon_spirv_io(&fp->stage[1], 4, &fs) || !vs.position)
        return 0;
    static const uint8_t vertex_formats[3][4] = {
        {NVN_FORMAT_R32F, NVN_FORMAT_RG32F, NVN_FORMAT_RGB32F, NVN_FORMAT_RGBA32F},
        {NVN_FORMAT_R32UI, NVN_FORMAT_RG32UI, NVN_FORMAT_RGB32UI, NVN_FORMAT_RGBA32UI},
        {NVN_FORMAT_R32I, NVN_FORMAT_RG32I, NVN_FORMAT_RGB32I, NVN_FORMAT_RGBA32I},
    };
    static const uint32_t color_formats[] = {0, NVN_FORMAT_RGBA8, NVN_FORMAT_RGBA32UI, NVN_FORMAT_RGBA32I};
    *d = (nvn_gpu_pipe_desc){.samples = 1, .prim = NVN_DRAW_PRIMITIVE_TRIANGLES, .dfmt = NVN_FORMAT_DEPTH32F};
    d->poly = (poly_st){NVN_FACE_NONE, NVN_FRONT_FACE_CCW, NVN_POLYGON_MODE_FILL, 0};
    d->color = (color_st){0, NVN_LOGIC_OP_COPY, NVN_ALPHA_FUNC_ALWAYS};
    d->ds = (ds_st){.dt = 1, .dw = 1, .df = NVN_DEPTH_FUNC_LEQUAL};
    uint32_t attribs = 0, stride = 0;
    for (uint32_t i = 0; i < CANON_IO_LOCATIONS; ++i) {
        const struct canon_io_slot a = vs.in[i], f = fs.in[i], v = vs.out[i], c = fs.out[i];
        if (f.scalar && (f.scalar != v.scalar || f.components != v.components || (f.scalar != CANON_F32 && !f.flat)))
            return 0;
        if (a.scalar) {
            if (i >= 16) return 0;
            d->attr[i] = (va_st){.fmt = vertex_formats[a.scalar - 1][a.components - 1], .offset = stride};
            stride += 4 * a.components;
            attribs |= 1u << i;
        }
        if (c.scalar) {
            if (i >= 8) return 0;
            d->cfmt[i] = color_formats[c.scalar];
            d->lmap[i] = (uint8_t)i;
            d->chmask.mask |= 0xfu << (i * 4);
        }
    }
    // The stage metadata carries the attributed locations; the module determines their numeric types.
    if (fp->stage[0].attr_mask != attribs) return 0;
    d->stream[0].stride = stride;
    // For pairs-only packs the shader's declared slots are our attachment mask.
    return !hint || canon_apply_hint(d, hint, d->chmask.mask);
}
