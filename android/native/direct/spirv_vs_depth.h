// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
#ifndef S2A_SPIRV_VS_DEPTH_H
#define S2A_SPIRV_VS_DEPTH_H

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "../../../graphics/third_party/spirv_cross/GLSL.std.450.h"
#include "../../../graphics/third_party/spirv_cross/spirv.h"

enum {
    VSDEPTH_MAX_BYTES = 512 * 1024,
    VSDEPTH_MAX_EXITS = 64,
    VSDEPTH_MAX_BOUND = 0x3fffff,
    VSDEPTH_EXIT_WORDS = 36,
    VSDEPTH_EXIT_IDS = 6,
    VSDEPTH_GLSL_IMPORT_WORDS = 6
};

struct vsdepth_layout {
    size_t mem_model_at, types_at, functions_at, iface_at, iface_end;
    size_t exits[VSDEPTH_MAX_EXITS];
    uint32_t count, entry, glsl, f32, vec4, int32, position_block;
};

static const char *vsdepth_layout_read(const uint32_t *w, size_t n, struct vsdepth_layout *layout) {
    uint32_t function = 0;
    int entry_body = 0, late_preamble = 0;
    size_t preamble_end = 5;
    for (size_t i = 5; i < n;) {
        const uint32_t *p = w + i;
        const unsigned wc = p[0] >> 16, op = p[0] & 0xffffu;
        if (!wc || wc > n - i) return "vsdepth_instruction_size";
        const int preamble = op == SpvOpCapability || op == SpvOpExtension || op == SpvOpExtInstImport;
        if (i == preamble_end && (preamble || op == SpvOpNop)) preamble_end = i + wc;
        else if (preamble) late_preamble = 1;
        if (!layout->types_at && op >= SpvOpTypeVoid && op <= SpvOpTypeForwardPointer)
            layout->types_at = i;
        switch (op) {
        case SpvOpEntryPoint: {
            if (layout->entry || wc < 5 || p[1] != SpvExecutionModelVertex || function ||
                !p[2] || p[2] >= w[3]) return "vsdepth_entry";
            const char *name = (const char *)(p + 3);
            const char *end = memchr(name, 0, (wc - 3) * sizeof *p);
            if (!end || end == name) return "vsdepth_entry";
            layout->entry = p[2];
            layout->iface_at = i + 4 + (size_t)(end - name) / sizeof *p;
            layout->iface_end = i + wc;
            break;
        }
        case SpvOpMemoryModel:
            if (layout->mem_model_at || wc != 3) return "vsdepth_memory_model";
            layout->mem_model_at = i;
            break;
        case SpvOpExtInstImport:
            if (wc == VSDEPTH_GLSL_IMPORT_WORDS && !memcmp(p + 2, "GLSL.std.450", sizeof "GLSL.std.450")) {
                if (layout->glsl || !p[1] || p[1] >= w[3]) return "vsdepth_glsl_import";
                layout->glsl = p[1];
            }
            break;
        case SpvOpCapability:
            if (wc == 2 && p[1] == SpvCapabilityTransformFeedback) return "vsdepth_xfb";
            break;
        case SpvOpExecutionMode:
            if (wc >= 3 && p[2] == SpvExecutionModeXfb) return "vsdepth_xfb";
            break;
        case SpvOpDecorationGroup:
        case SpvOpGroupDecorate:
        case SpvOpGroupMemberDecorate:
            return "vsdepth_decoration_group";
        case SpvOpDecorate:
            if (wc >= 3 && (p[2] == SpvDecorationXfbBuffer || p[2] == SpvDecorationXfbStride))
                return "vsdepth_xfb";
            break;
        case SpvOpMemberDecorate:
            if (wc >= 4 && (p[3] == SpvDecorationXfbBuffer || p[3] == SpvDecorationXfbStride))
                return "vsdepth_xfb";
            if (wc == 5 && p[3] == SpvDecorationBuiltIn && p[4] == SpvBuiltInPosition) {
                if (layout->position_block || p[2] != 0 || !p[1] || p[1] >= w[3])
                    return "vsdepth_position";
                layout->position_block = p[1];
            }
            break;
        case SpvOpTypeFloat:
            if (wc == 3 && p[2] == 32) layout->f32 = p[1];
            break;
        case SpvOpTypeInt:
            if (wc == 4 && p[2] == 32 && !layout->int32) layout->int32 = p[1];
            break;
        case SpvOpTypeVector:
            if (wc == 4 && layout->f32 && p[2] == layout->f32 && p[3] == 4)
                layout->vec4 = p[1];
            break;
        case SpvOpFunction:
            if (wc != 5 || function || !p[2] || p[2] >= w[3]) return "vsdepth_function";
            if (!layout->functions_at) layout->functions_at = i;
            function = p[2];
            if (function == layout->entry && entry_body++) return "vsdepth_entry";
            break;
        case SpvOpFunctionEnd:
            if (wc != 1 || !function) return "vsdepth_function";
            function = 0;
            break;
        case SpvOpReturn:
            if (function && function == layout->entry) {
                if (wc != 1) return "vsdepth_instruction_size";
                if (layout->count == VSDEPTH_MAX_EXITS) return "vsdepth_exit_limit";
                layout->exits[layout->count++] = i;
            }
            break;
        case SpvOpReturnValue:
        case SpvOpKill:
        case SpvOpTerminateInvocation:
        case SpvOpDemoteToHelperInvocation:
            if (function && function == layout->entry) return "vsdepth_entry_termination";
            break;
        default:
            break;
        }
        i += wc;
    }
    if (function || !entry_body || !layout->types_at || layout->types_at >= layout->functions_at)
        return "vsdepth_entry";
    if (!layout->count) return "vsdepth_no_return";
    if (layout->mem_model_at != preamble_end || layout->mem_model_at >= layout->types_at || late_preamble)
        return "vsdepth_memory_model";
    if (!layout->position_block || !layout->f32 || layout->f32 >= w[3] ||
        !layout->vec4 || layout->vec4 >= w[3] || layout->int32 >= w[3])
        return "vsdepth_position";
    return NULL;
}

struct vsdepth_operands {
    uint32_t position, ptr_f32, index[4], half;
};

static const char *vsdepth_operands_read(const uint32_t *w, const struct vsdepth_layout *layout,
                                         struct vsdepth_operands *args) {
    uint32_t ptr_position = 0;
    int block = 0, position_type = 0;
    for (size_t i = 5; i < layout->functions_at; i += w[i] >> 16) {
        const uint32_t *p = w + i;
        const unsigned wc = p[0] >> 16, op = p[0] & 0xffffu;
        if (op == SpvOpDecorate && wc == 3 && p[1] == layout->position_block && p[2] == SpvDecorationBlock) {
            block = 1;
        } else if (op == SpvOpTypeStruct && wc >= 3 && p[1] == layout->position_block) {
            position_type = p[2] == layout->vec4;
        } else if (op == SpvOpTypePointer && wc == 4 && p[2] == SpvStorageClassOutput) {
            if (p[3] == layout->position_block) ptr_position = p[1];
            if (p[3] == layout->f32) args->ptr_f32 = p[1];
        } else if (op == SpvOpVariable && wc >= 4 && ptr_position && p[1] == ptr_position) {
            if (p[3] != SpvStorageClassOutput || args->position) return "vsdepth_position";
            args->position = p[2];
        } else if (op == SpvOpConstant && wc == 4) {
            if (p[1] == layout->f32 && p[3] == 0x3f000000u) args->half = p[2];
            if (p[1] == layout->int32 && (p[3] == 0 || p[3] == 2 || p[3] == 3))
                args->index[p[3]] = p[2];
        }
    }
    if (!block || !position_type || !args->position || args->position >= w[3] ||
        args->ptr_f32 >= w[3] || args->half >= w[3] ||
        args->index[0] >= w[3] || args->index[2] >= w[3] || args->index[3] >= w[3])
        return "vsdepth_position";
    for (size_t i = layout->iface_at; i < layout->iface_end; i++)
        if (w[i] == args->position) return NULL;
    return "vsdepth_position_interface";
}

#define VSDEPTH_OP(op, words) (((uint32_t)(words) << 16) | (op))

// Input stays owned by the caller. On refusal *out is NULL and the result is a stable reason.
static const char *s2a_spirv_vs_depth(const uint32_t *w, size_t bytes, int reduced_precision,
                                    uint32_t **out, size_t *out_bytes) {
    *out = NULL;
    *out_bytes = 0;
    if (bytes > VSDEPTH_MAX_BYTES) return "vsdepth_size_limit";
    if (!w || bytes < 20 || bytes % sizeof *w || w[0] != SpvMagicNumber || w[4])
        return "vsdepth_header";
    if (!w[3] || w[3] > VSDEPTH_MAX_BOUND) return "vsdepth_id_limit";
    const size_t n = bytes / sizeof *w;
    struct vsdepth_layout layout = {0};
    const char *why = vsdepth_layout_read(w, n, &layout);
    if (why) return why;
    struct vsdepth_operands args = {0};
    why = vsdepth_operands_read(w, &layout, &args);
    if (why) return why;

    uint32_t declarations[24];
    size_t nd = 0;
    uint32_t next = w[3];
    const size_t import_words = layout.glsl ? 0 : VSDEPTH_GLSL_IMPORT_WORDS;
    if (import_words) layout.glsl = next++;
    uint32_t int32 = layout.int32;
    if (!args.ptr_f32) {
        args.ptr_f32 = next++;
        uint32_t p[] = {VSDEPTH_OP(SpvOpTypePointer, 4), args.ptr_f32, SpvStorageClassOutput, layout.f32};
        memcpy(declarations + nd, p, sizeof p);
        nd += 4;
    }
    if (!int32) {
        int32 = next++;
        uint32_t t[] = {VSDEPTH_OP(SpvOpTypeInt, 4), int32, 32, 0};
        memcpy(declarations + nd, t, sizeof t);
        nd += 4;
    }
    const unsigned indices[] = {0, 2, 3};
    for (unsigned i = 0; i < sizeof indices / sizeof indices[0]; i++) {
        unsigned value = indices[i];
        if (args.index[value]) continue;
        args.index[value] = next++;
        uint32_t c[] = {VSDEPTH_OP(SpvOpConstant, 4), int32, args.index[value], value};
        memcpy(declarations + nd, c, sizeof c);
        nd += 4;
    }
    if (!args.half) {
        args.half = next++;
        uint32_t c[] = {VSDEPTH_OP(SpvOpConstant, 4), layout.f32, args.half, 0x3f000000u};
        memcpy(declarations + nd, c, sizeof c);
        nd += 4;
    }

    const uint32_t bound = next + VSDEPTH_EXIT_IDS * layout.count;
    if (bound > VSDEPTH_MAX_BOUND) return "vsdepth_id_limit";
    const size_t na = reduced_precision ? 0 : 6 * layout.count;
    const size_t total = n + import_words + na + nd + VSDEPTH_EXIT_WORDS * layout.count;
    uint32_t *patched = malloc(total * sizeof *patched);
    if (!patched) return "vsdepth_nomem";

    const size_t prefix_words = import_words ? layout.mem_model_at : layout.types_at;
    memcpy(patched, w, prefix_words * sizeof *w);
    patched[3] = bound;
    size_t dst = prefix_words;
    if (import_words) {
        // SPIR-V module layout puts extended instruction imports before OpMemoryModel.
        uint32_t ext[VSDEPTH_GLSL_IMPORT_WORDS] = {VSDEPTH_OP(SpvOpExtInstImport, VSDEPTH_GLSL_IMPORT_WORDS), layout.glsl};
        memcpy(ext + 2, "GLSL.std.450", sizeof "GLSL.std.450");
        memcpy(patched + dst, ext, sizeof ext);
        dst += import_words;
        const size_t pre_types = layout.types_at - prefix_words;
        memcpy(patched + dst, w + prefix_words, pre_types * sizeof *w);
        dst += pre_types;
    }
    if (na) {
        for (uint32_t i = 0; i < layout.count; i++) {
            uint32_t half_w = next + VSDEPTH_EXIT_IDS * i + 4;
            uint32_t decorate[] = {
                VSDEPTH_OP(SpvOpDecorate, 3), half_w, SpvDecorationNoContraction,
                VSDEPTH_OP(SpvOpDecorate, 3), half_w + 1, SpvDecorationNoContraction
            };
            memcpy(patched + dst, decorate, sizeof decorate);
            dst += 6;
        }
    }
    const size_t types_words = layout.functions_at - layout.types_at;
    memcpy(patched + dst, w + layout.types_at, types_words * sizeof *w);
    dst += types_words;
    memcpy(patched + dst, declarations, nd * sizeof *w);
    dst += nd;
    size_t src = layout.functions_at;
    for (uint32_t i = 0; i < layout.count; i++) {
        const size_t prefix = layout.exits[i] - src;
        memcpy(patched + dst, w + src, prefix * sizeof *w);
        dst += prefix;
        src = layout.exits[i];
        const uint32_t zp = next++, wp = next++, z = next++, v_w = next++, half_w = next++, result = next++;
        // Match Ryujinx PrepareForVertexReturn, including its multiply before the explicit Fma.
        const uint32_t epilogue[] = {
            VSDEPTH_OP(SpvOpAccessChain, 6), args.ptr_f32, zp, args.position, args.index[0], args.index[2],
            VSDEPTH_OP(SpvOpAccessChain, 6), args.ptr_f32, wp, args.position, args.index[0], args.index[3],
            VSDEPTH_OP(SpvOpLoad, 4), layout.f32, z, zp,
            VSDEPTH_OP(SpvOpLoad, 4), layout.f32, v_w, wp,
            VSDEPTH_OP(SpvOpFMul, 5), layout.f32, half_w, v_w, args.half,
            VSDEPTH_OP(SpvOpExtInst, 8), layout.f32, result, layout.glsl, GLSLstd450Fma, z, args.half, half_w,
            VSDEPTH_OP(SpvOpStore, 3), zp, result
        };
        _Static_assert(sizeof epilogue == VSDEPTH_EXIT_WORDS * sizeof(uint32_t), "wrong epilogue size");
        memcpy(patched + dst, epilogue, sizeof epilogue);
        dst += VSDEPTH_EXIT_WORDS;
    }
    memcpy(patched + dst, w + src, (n - src) * sizeof *w);
    *out = patched;
    *out_bytes = total * sizeof *patched;
    return NULL;
}

#undef VSDEPTH_OP
#endif
