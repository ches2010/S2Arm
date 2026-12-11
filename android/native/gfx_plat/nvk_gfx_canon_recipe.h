// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
#pragma once

#include "nvn_pso_skey.h"

struct canon_recipe_hint {
    uint8_t cfmt[8], dfmt, sfmt, blend_en;
    uint16_t inst_locs;
    uint32_t chmask;
    blend_st blend[8];
};

enum canon_row {
    CANON_ROW_IGNORE, CANON_ROW_RECIPE, CANON_ROW_MALFORMED, CANON_ROW_VS_ONLY,
    CANON_ROW_PASS_FLAGS, CANON_ROW_ADV_BLEND, CANON_ROW_SRC1, CANON_ROW_BAD_BLEND,
    CANON_ROW_FORMAT_CLASS, CANON_ROW_UNMAPPED, CANON_ROW_COUNT,
};

static int canon_nibble(unsigned char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static int canon_unhex(const char *s, uint8_t *out, size_t n) {
    for (size_t i = 0; i < n; ++i) {
        const int a = canon_nibble(s[2 * i]), b = canon_nibble(s[2 * i + 1]);
        if (a < 0 || b < 0) return 0;
        out[i] = (uint8_t)(a * 16 + b);
    }
    return 1;
}

static uint32_t canon_le32(const uint8_t *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static uint64_t canon_le64(const uint8_t *p) {
    return canon_le32(p) | (uint64_t)canon_le32(p + 4) << 32;
}

// Exact ordinary attachment counterparts in nvn_fmt_mtl.c. A Metal format
// shared with an expanded or substituted NVN format maps to its exact one.
static uint8_t canon_mtl_format(uint32_t format) {
    static const uint8_t nvn[] = {
        [10] = NVN_FORMAT_R8, [12] = NVN_FORMAT_R8SN, [13] = NVN_FORMAT_R8UI, [14] = NVN_FORMAT_R8I,
        [20] = NVN_FORMAT_R16, [22] = NVN_FORMAT_R16SN, [23] = NVN_FORMAT_R16UI, [24] = NVN_FORMAT_R16I,
        [25] = NVN_FORMAT_R16F,
        [30] = NVN_FORMAT_RG8, [32] = NVN_FORMAT_RG8SN, [33] = NVN_FORMAT_RG8UI, [34] = NVN_FORMAT_RG8I,
        [53] = NVN_FORMAT_R32UI, [54] = NVN_FORMAT_R32I, [55] = NVN_FORMAT_R32F,
        [60] = NVN_FORMAT_RG16, [62] = NVN_FORMAT_RG16SN, [63] = NVN_FORMAT_RG16UI, [64] = NVN_FORMAT_RG16I,
        [65] = NVN_FORMAT_RG16F,
        [70] = NVN_FORMAT_RGBA8, [71] = NVN_FORMAT_RGBA8_SRGB, [72] = NVN_FORMAT_RGBA8SN,
        [73] = NVN_FORMAT_RGBA8UI, [74] = NVN_FORMAT_RGBA8I, [80] = NVN_FORMAT_BGRA8,
        [81] = NVN_FORMAT_BGRA8_SRGB,
        [90] = NVN_FORMAT_RGB10A2, [91] = NVN_FORMAT_RGB10A2UI, [92] = NVN_FORMAT_R11G11B10F,
        [93] = NVN_FORMAT_RGB9E5F,
        [103] = NVN_FORMAT_RG32UI, [104] = NVN_FORMAT_RG32I, [105] = NVN_FORMAT_RG32F,
        [110] = NVN_FORMAT_RGBA16, [112] = NVN_FORMAT_RGBA16SN, [113] = NVN_FORMAT_RGBA16UI,
        [114] = NVN_FORMAT_RGBA16I, [115] = NVN_FORMAT_RGBA16F,
        [123] = NVN_FORMAT_RGBA32UI, [124] = NVN_FORMAT_RGBA32I, [125] = NVN_FORMAT_RGBA32F,
        [250] = NVN_FORMAT_DEPTH16, [252] = NVN_FORMAT_DEPTH32F, [253] = NVN_FORMAT_STENCIL8,
        [255] = NVN_FORMAT_DEPTH24_STENCIL8, [260] = NVN_FORMAT_DEPTH32F_STENCIL8,
    };
    return format < sizeof nvn ? nvn[format] : 0;
}

static int canon_blend_factor_valid(uint32_t factor) {
    return (factor >= NVN_BLEND_FUNC_ZERO && factor <= NVN_BLEND_FUNC_SRC_ALPHA_SATURATE) ||
        (factor >= NVN_BLEND_FUNC_CONSTANT_COLOR && factor <= NVN_BLEND_FUNC_ONE_MINUS_CONSTANT_ALPHA);
}

// pso_layout.json and nvn_pso_skey.h define the on-disk 64-bit LE ABI.
// Rejection after both keys are proven preserves the pair for Canon fallback.
static enum canon_row canon_recipe_row(const char *row, size_t length, uint8_t key[2][8],
                                        struct canon_recipe_hint *hint) {
    enum {
        NAME_BYTES = 24, STAGE = 48, MERGED = 50, FZ = 51, VS_PTR = 88, FS_PTR = 96,
        CFMT = 104, DFMT = 136, SFMT = 140, SAMPLES = 144, BLEND_EN = 148, CHMASK = 152,
        PASS_FLAGS = 156, BLEND = 160, ATTR = 224, STREAM = 288, FSFN_PTR = 424, KEY_BYTES = 432,
    };
    if (length < 2 || row[0] != 'R' || row[1] != '\t') return CANON_ROW_IGNORE;
    uint8_t b[KEY_BYTES];
    if (length != 2 + KEY_BYTES * 2 || !canon_unhex(row + 2, b, sizeof b) ||
        canon_le64(b + VS_PTR) || canon_le64(b + FS_PTR) || canon_le64(b + FSFN_PTR) ||
        b[STAGE] != 0 || memcmp(b + 16, "_b", 3) || !canon_unhex((const char *)b, key[0], 8))
        return CANON_ROW_MALFORMED;
    const char *fs = (const char *)b + NAME_BYTES;
    if (!fs[0]) return CANON_ROW_VS_ONLY;
    if (b[STAGE + 1] != 1 || memcmp(fs + 16, "_b", 3) || !canon_unhex(fs, key[1], 8))
        return CANON_ROW_MALFORMED;
    if (b[MERGED] || b[FZ] || canon_le32(b + PASS_FLAGS) || canon_le32(b + SAMPLES) > 1)
        return CANON_ROW_PASS_FLAGS;
    pso_key k = {.dfmt = canon_le32(b + DFMT), .sfmt = canon_le32(b + SFMT)};
    for (unsigned i = 0; i < 8; ++i) k.cfmt[i] = canon_le32(b + CFMT + i * 4);
    if (pso_key_fmt_bad(&k)) return CANON_ROW_FORMAT_CLASS;
    *hint = (struct canon_recipe_hint){.dfmt = canon_mtl_format(k.dfmt), .sfmt = canon_mtl_format(k.sfmt),
                                       .chmask = canon_le32(b + CHMASK)};
    if ((k.dfmt && !hint->dfmt) || (k.sfmt && !hint->sfmt) ||
        (hint->dfmt && hint->sfmt && hint->dfmt != hint->sfmt))
        return CANON_ROW_UNMAPPED;
    const uint32_t blend_en = canon_le32(b + BLEND_EN);
    for (unsigned i = 0; i < 8; ++i) {
        hint->cfmt[i] = canon_mtl_format(k.cfmt[i]);
        if (k.cfmt[i] && !hint->cfmt[i]) return CANON_ROW_UNMAPPED;
        const uint64_t bits = canon_le64(b + BLEND + i * 8);
        const blend_st blend = {
            .target = i, .src_rgb = (bits >> 3) & 127, .dst_rgb = (bits >> 10) & 127,
            .src_a = (bits >> 17) & 127, .dst_a = (bits >> 24) & 127,
            .eq_rgb = (bits >> 31) & 7, .eq_a = (bits >> 34) & 7, .adv_mode = (bits >> 37) & 63,
        };
        if (blend.adv_mode) return CANON_ROW_ADV_BLEND;
        if (pso_blend_src1(blend.src_rgb) || pso_blend_src1(blend.dst_rgb) ||
            pso_blend_src1(blend.src_a) || pso_blend_src1(blend.dst_a)) return CANON_ROW_SRC1;
        if (!hint->cfmt[i] || !(blend_en & (1u << i))) continue;
        if (!canon_blend_factor_valid(blend.src_rgb) || !canon_blend_factor_valid(blend.dst_rgb) ||
            !canon_blend_factor_valid(blend.src_a) || !canon_blend_factor_valid(blend.dst_a) ||
            blend.eq_rgb < NVN_BLEND_EQUATION_ADD || blend.eq_rgb > NVN_BLEND_EQUATION_MAX ||
            blend.eq_a < NVN_BLEND_EQUATION_ADD || blend.eq_a > NVN_BLEND_EQUATION_MAX)
            return CANON_ROW_BAD_BLEND;
        hint->blend_en |= 1u << i;
        hint->blend[i] = blend;
    }
    for (unsigned i = 0; i < 16; ++i) {
        const uint32_t attr = canon_le32(b + ATTR + i * 4);
        const unsigned stream = attr >> 27;
        if ((attr & 255) && stream < 16 && canon_le32(b + STREAM + stream * 8 + 4))
            hint->inst_locs |= 1u << i;
    }
    return CANON_ROW_RECIPE;
}

static unsigned canon_active_slots(const struct canon_recipe_hint *hint) {
    unsigned active = 0;
    for (unsigned i = 0; i < 8; ++i)
        if (hint->cfmt[i]) active |= 1u << i;
    return active;
}

// The parser already excludes dual-source, advanced blend, MSAA and alpha to
// coverage. The remaining conditions match float_blend_nan_slots in Vulkan.
static unsigned canon_nan_guard_slots(const struct canon_recipe_hint *hint) {
    unsigned slots = 0;
    for (unsigned i = 0; i < 8; ++i) {
        const blend_st *b = &hint->blend[i];
        if (hint->cfmt[i] == NVN_FORMAT_RGBA16F && (hint->blend_en & (1u << i)) &&
            (hint->chmask >> (4 * i) & 7u) && b->eq_rgb == NVN_BLEND_EQUATION_ADD &&
            b->src_rgb == NVN_BLEND_FUNC_SRC_ALPHA && b->dst_rgb == NVN_BLEND_FUNC_ONE_MINUS_SRC_ALPHA)
            slots |= 1u << i;
    }
    return slots;
}
