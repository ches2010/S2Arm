// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// 真 Vulkan 计算输出压缩块，Arm 解码器和宿主 BC 解码器逐纹素对拍。
#define main backend_fixture_main
#define nvn_plat_flag backend_fixture_flag
#define nvn_plat_log backend_fixture_log
#define __wrap_vkGetPhysicalDeviceFormatProperties backend_fixture_format_properties
#include "t_backend_vk.c"
#undef __wrap_vkGetPhysicalDeviceFormatProperties
#undef nvn_plat_log
#undef nvn_plat_flag
#undef main
#include "astcenc.h"
#include "backend_vulkan_bc1_astc_spv.h"
#include "nvn_bcdec.h"
#include "nvn_deswizzle.h"

static int bc_timing, cold_fixture;
static unsigned bc_timed_dispatches, bc_missing_dispatches;
void nvn_plat_log(int level, const char *category, const char *message) {
    if (!strcmp(category, "bc-upload")) {
        if (strstr(message, "dispatch path=rgba8 format=0x42 blocks=1 ") == message) {
            if (strstr(message, "gpu_ns=missing")) bc_missing_dispatches++;
            else if (strstr(message, "gpu_ns=")) bc_timed_dispatches++;
        }
    }
    backend_fixture_log(level, category, message);
}

int nvn_plat_flag(const char *name, int dflt) {
    if (!strcmp(name, "nvk_bc_upload_time")) return bc_timing;
    if (cold_fixture && !strcmp(name, "nvk_texmem")) return 0;   // 每张夹具图计一次真实分配
    return backend_fixture_flag(name, dflt);
}

// 仅在开会话时替换能力记录，核对后端声明。这里不创建 ASTC 图像。
static int check_snapshot_caps(void) {
    static const struct {
        VkBool32 bc, astc;
        int timing, snapshot;
    } cases[] = {
        {VK_FALSE, VK_TRUE, 0, 1},
        {VK_TRUE, VK_TRUE, 0, 0},
        {VK_FALSE, VK_FALSE, 0, 0},
        {VK_FALSE, VK_FALSE, 1, 1},
    };
    const VkPhysicalDeviceFeatures features = g_dev.core_features;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        g_dev.core_features.textureCompressionBC = cases[i].bc;
        g_dev.core_features.textureCompressionASTC_LDR = cases[i].astc;
        bc_timing = cases[i].timing;
        const int opened = open_backend();
        g_dev.core_features = features;
        if (!opened) return 0;
        nvn_gpu_caps caps;
        nvn_gpu_caps_get(&caps);
        const int snapshot = (caps.caps & NVN_GPU_CAP_BC1_SNAPSHOT) != 0;
        printf("BC1 snapshot caps BC=%u ASTC=%u timing=%d expected=%d snapshot=%d\n",
               cases[i].bc, cases[i].astc, cases[i].timing, cases[i].snapshot, snapshot);
        CHECK(snapshot == cases[i].snapshot,
              "BC1 snapshot default caps BC=%u ASTC=%u timing=%d expected=%d got=%d",
              cases[i].bc, cases[i].astc, cases[i].timing, cases[i].snapshot, snapshot);
        nvn_gpu_err err = {0};
        const int closed = OK(nvn_gpu_close(5000000000ull, &err));
        CHECK(closed, "BC1 snapshot caps close: %s", err.why);
        if (!closed) return 0;
    }
    return 1;
}

enum { BLOCK_X = 64, BLOCK_Y = 64, BLOCKS = BLOCK_X * BLOCK_Y,
       WIDTH = BLOCK_X * 4, HEIGHT = BLOCK_Y * 4, PIXELS = WIDTH * HEIGHT,
       MAX_COLOR_ERROR = 2 };
static uint32_t source[BLOCKS][2];
static uint8_t expected[PIXELS * 4], pixels[PIXELS * 4];

static uint32_t random_word(uint32_t *state) {
    *state ^= *state << 13;
    *state ^= *state >> 17;
    *state ^= *state << 5;
    return *state;
}

static void fill_opaque(void) {
    uint32_t state = 0x12345678u;
    for (unsigned i = 0; i < BLOCKS; i++) {
        const uint32_t endpoints = random_word(&state);
        uint32_t c0 = endpoints & 0xffffu, c1 = endpoints >> 16;
        if ((i & 1) && c0 < c1) { const uint32_t tmp = c0; c0 = c1; c1 = tmp; }
        else if (!(i & 1) && c0 > c1) { const uint32_t tmp = c0; c0 = c1; c1 = tmp; }
        uint32_t selector = random_word(&state);
        if (c0 <= c1) selector &= ~((selector & (selector >> 1)) & 0x55555555u);
        source[i][0] = c0 | (c1 << 16);
        source[i][1] = selector;
    }
    source[0][0] = 0x12341234u;
    source[0][1] = 0xa4a4a4a4u;   // 相同端点加中间色
    source[1][0] = 0x07e0f800u;
    source[1][1] = 0xe4e4e4e4u;   // 四色各索引依次出现
}

static void sample_comparison(const uint8_t *astc, enum astcenc_profile profile) {
    struct astcenc_config config;
    struct astcenc_context *ctx = NULL;
    enum astcenc_error e = astcenc_config_init(profile, 4, 4, 1, ASTCENC_PRE_FASTEST,
                                                ASTCENC_FLG_DECOMPRESS_ONLY, &config);
    if (e == ASTCENC_SUCCESS) e = astcenc_context_alloc(&config, 1, &ctx, NULL);
    CHECK(e == ASTCENC_SUCCESS, "BC1 ASTC reference decoder init: %s", astcenc_get_error_string(e));
    if (!ctx) return;
    void *planes[] = {pixels};
    const struct astcenc_swizzle swizzle = {ASTCENC_SWZ_R, ASTCENC_SWZ_G, ASTCENC_SWZ_B, ASTCENC_SWZ_A};
    struct astcenc_image image = {.dim_x = WIDTH, .dim_y = HEIGHT, .dim_z = 1, .data_type = ASTCENC_TYPE_U8, .data = planes};
    e = astcenc_decompress_image(ctx, astc, BLOCKS * 16, &image, &swizzle, 0);
    CHECK(e == ASTCENC_SUCCESS, "BC1 ASTC reference decoder: %s", astcenc_get_error_string(e));
    unsigned invalid = 0;
    for (unsigned i = 0; i < BLOCKS; i++) {
        struct astcenc_block_info info;
        if (astcenc_get_block_info(ctx, astc + i * 16, &info) != ASTCENC_SUCCESS || info.is_error_block) invalid++;
    }
    CHECK(invalid == 0, "BC1 ASTC opaque invalid blocks=%u", invalid);
    unsigned max_delta = 0, rgb_bad = 0, alpha_bad = 0;
    if (e == ASTCENC_SUCCESS) for (unsigned p = 0; p < PIXELS; p++) {
        for (unsigned c = 0; c < 3; c++) {
            unsigned delta = (unsigned)abs((int)pixels[p * 4 + c] - (int)expected[p * 4 + c]);
            if (delta > max_delta) max_delta = delta;
            if (delta > MAX_COLOR_ERROR) rgb_bad++;
        }
        if (pixels[p * 4 + 3] != expected[p * 4 + 3]) alpha_bad++;
    }
    printf("BC1 ASTC profile=%d blocks=%u pixels=%u max_rgb_error=%u rgb_bad=%u alpha_bad=%u\n",
           (int)profile, BLOCKS, PIXELS, max_delta, rgb_bad, alpha_bad);
    CHECK(rgb_bad == 0 && alpha_bad == 0, "BC1 ASTC decoded opaque texels must match BC1");
    astcenc_context_free(ctx);
}

static int encode(nvn_gpu_pipe pipe, unsigned nblocks, nvn_gpu_buf in, nvn_gpu_buf out, uint64_t serial) {
    nvn_gpu_cmd cmd = begin_cmd();
    nvn_gpu_binding b[2] = {
        {.ent = 0, .cls = NVN_GPU_RES_SSBO, .u.b = {in, 0, sizeof source}},
        {.ent = 1, .cls = NVN_GPU_RES_SSBO, .u.b = {out, 0, (BLOCKS + 1) * 16}},
    };
    nvn_gpu_set_pipe(cmd, pipe);
    nvn_gpu_bind(cmd, NVN_GPU_SH_CS, b, 2);
    nvn_gpu_push(cmd, NVN_GPU_SH_CS, 0, &nblocks, sizeof nblocks);
    nvn_gpu_dispatch(cmd, pipe, (nblocks + 63) / 64, 1, 1, NULL, 0);
    nvn_gpu_err e = {0};
    const int ok = OK(nvn_gpu_cmd_commit(cmd, serial, on_done, NULL, &e)) &&
                   OK(nvn_gpu_fence_wait(serial, S2A_TEST_FENCE_NS, &e));
    CHECK(ok, "BC1 ASTC fixture submit: %s", e.why);
    return ok;
}

// 同版宿主无 ASTC，仍可通过实际纹理入口核 RGBA8 回落路径与原压缩字节。
static void transparent_fallback(void) {
    static const uint8_t opaque[8] = {0x00, 0xf8, 0x1f, 0, 0, 0, 0, 0};
    static const uint8_t transparent[8] = {0xe0, 0x07, 0x00, 0xf8, 0xff, 0xff, 0xff, 0xff};
    const uint32_t bit = 1u << (NVN_FORMAT_RGBA_DXT1 - NVN_FORMAT_RGB_DXT1);
    const uint32_t old_mask = g_dev.bc_decode_mask;
    const VkBool32 old_astc = g_dev.core_features.textureCompressionASTC_LDR;
    const VkBool32 old_bc = g_dev.core_features.textureCompressionBC;
    g_dev.bc_decode_mask |= bit;
    // 能力负控只删设备事实。即使给不透明提示，缺 ASTC 时仍须走 RGBA8。
    g_dev.core_features.textureCompressionASTC_LDR = VK_FALSE;
    g_dev.core_features.textureCompressionBC = VK_FALSE;
    nvn_gpu_tex tex = make_tex(4, 4, NVN_FORMAT_RGBA_DXT1,
        NVN_GPU_TEX_SAMPLED | NVN_GPU_TEX_CPU_UPLOAD | NVN_GPU_TEX_BC1_OPAQUE);
    g_dev.core_features.textureCompressionASTC_LDR = old_astc;
    g_dev.core_features.textureCompressionBC = old_bc;
    nvn_gpu_tex rgba = make_tex(4, 4, NVN_FORMAT_RGBA8, NVN_GPU_TEX_SAMPLED);
    nvn_gpu_buf update = make_buf(8, NVN_GPU_MEM_SHARED, transparent);
    nvn_gpu_buf result = make_buf(72, NVN_GPU_MEM_SHARED, NULL);
    if (tex && rgba && update && result) {
        nvn_gpu_cmd cmd = begin_cmd();
        nvn_gpu_tex_upload(cmd, tex, 0, 0, NULL, opaque, 8, 8);
        nvn_gpu_copy_tex(cmd, tex, 0, 0, NULL, rgba, 0, 0, NULL);
        nvn_gpu_copy_tex_buf(cmd, rgba, 0, 0, NULL, result, 0, 16, 64);
        nvn_gpu_copy_buf_tex(cmd, update, 0, 8, 8, tex, 0, 0, NULL);
        nvn_gpu_copy_tex(cmd, tex, 0, 0, NULL, rgba, 0, 0, NULL);
        nvn_gpu_copy_tex_buf(cmd, tex, 0, 0, NULL, result, 64, 8, 8);
        nvn_gpu_buf pixels_after = make_buf(64, NVN_GPU_MEM_SHARED, NULL);
        if (pixels_after) nvn_gpu_copy_tex_buf(cmd, rgba, 0, 0, NULL, pixels_after, 0, 16, 64);
        nvn_gpu_err e = {0};
        int ok = OK(nvn_gpu_cmd_commit(cmd, 3, on_done, NULL, &e)) &&
                 OK(nvn_gpu_fence_wait(3, S2A_TEST_FENCE_NS, &e));
        CHECK(ok, "BC1 transparent fallback submit: %s", e.why);
        if (ok && pixels_after) {
            const uint8_t red[4] = {255, 0, 0, 255}, black[4] = {0};
            unsigned bad = 0;
            for (unsigned i = 0; i < 16; i++) {
                bad += memcmp(buf_cpu(result) + i * 4, red, 4) != 0;
                bad += memcmp(buf_cpu(pixels_after) + i * 4, black, 4) != 0;
            }
            CHECK(bad == 0, "BC1 opaque to transparent fallback mismatch=%u", bad);
            CHECK(!memcmp(buf_cpu(result) + 64, transparent, 8), "BC1 compressed copy must preserve original block");
        }
        if (pixels_after) nvn_gpu_buf_release(pixels_after, NULL, NULL);
        nvn_gpu_cmd aborted = begin_cmd();
        nvn_gpu_tex_upload(aborted, tex, 0, 0, NULL, opaque, 8, 8);
        nvn_gpu_cmd_abort(aborted);
        CHECK(bc_timed_dispatches == 2 && bc_missing_dispatches == 1,
              "BC1 RGBA8 per-dispatch timestamps expected=2 and missing=1 got=%u missing=%u",
              bc_timed_dispatches, bc_missing_dispatches);
    }
    if (tex) nvn_gpu_tex_release(tex);
    if (rgba) nvn_gpu_tex_release(rgba);
    if (update) nvn_gpu_buf_release(update, NULL, NULL);
    if (result) nvn_gpu_buf_release(result, NULL, NULL);
    g_dev.bc_decode_mask = old_mask;
}

static unsigned deswizzle_calls;
extern int __real_nvn_deswizzle(const nvn_texdesc *, unsigned, unsigned, const void *, void *, size_t);
int __wrap_nvn_deswizzle(const nvn_texdesc *d, unsigned level, unsigned layer, const void *src, void *dst, size_t pitch) {
    deswizzle_calls++;
    return __real_nvn_deswizzle(d, level, layer, src, dst, pitch);
}

static void plain_snapshot(void) {
    enum { LEVELS = 3, LAYERS = 2, BYTES = 128 };
    const unsigned pitch[LEVELS] = {24, 8, 8}, plane[LEVELS] = {48, 8, 8};
    const nvn_gpu_tex_desc desc = {
        .d = {.target = NVN_TEXTURE_TARGET_2D_ARRAY, .format = NVN_FORMAT_RGBA_DXT1,
              .width = 9, .height = 5, .depth = LAYERS, .levels = LEVELS, .samples = 1},
        .usage = NVN_GPU_TEX_SAMPLED | NVN_GPU_TEX_CPU_UPLOAD,
    };
    nvn_gpu_tex tex = NULL;
    nvn_gpu_err err = {0};
    const VkBool32 old_bc = g_dev.core_features.textureCompressionBC;
    const VkBool32 old_astc = g_dev.core_features.textureCompressionASTC_LDR;
    const uint32_t old_mask = g_dev.bc_decode_mask;
    g_dev.core_features.textureCompressionBC = VK_FALSE;
    g_dev.core_features.textureCompressionASTC_LDR = VK_FALSE;
    g_dev.bc_decode_mask |= 1u << (NVN_FORMAT_RGBA_DXT1 - NVN_FORMAT_RGB_DXT1);
    CHECK(OK(nvn_gpu_tex_create(&desc, &tex, &err)), "BC1 plain array: %s", err.why);
    nvn_texlayout layout;
    nvn_tex_layout(&desc.d, &layout);
    uint8_t *guest = calloc(1, (size_t)layout.size);
    nvn_gpu_buf back = make_buf(BYTES, NVN_GPU_MEM_SHARED, NULL);
    if (!tex || !guest || !back) {
        CHECK(0, "BC1 plain snapshot allocation");
        goto done;
    }
    uint32_t blocks[BYTES / 4];
    for (unsigned i = 0; i < BYTES / 8; i++) {
        blocks[2 * i] = (i & 1) ? 0xf80007e0u : 0x07e0f800u;
        blocks[2 * i + 1] = (i & 1) ? (0xaaaaaaaa ^ i) & 0xaaaaaaaau : 0xe4e4e4e4u ^ i;
    }
    blocks[BYTES / 4 - 2] = 0x12341234u;
    blocks[BYTES / 4 - 1] = 0xc0000000u;   // 最后一级最后一层的尾块，端点相等且选择码含 3
    size_t off = 0;
    for (unsigned l = 0; l < LEVELS; l++) for (unsigned a = 0; a < LAYERS; a++) {
        CHECK(nvn_swizzle(&desc.d, l, a, (uint8_t *)blocks + off, pitch[l], guest) == 0, "BC1 plain fixture swizzle");
        off += plane[l];
    }
    CHECK(off == BYTES, "BC1 plain fixture byte size");
    for (unsigned attempt = 0; attempt < 2; attempt++) {
        nvn_gpu_cmd cmd = begin_cmd();
        nvn_gpu_tex replacement = NULL;
        deswizzle_calls = 0;
        uint64_t plain_bytes = 0;
        int rc = nvn_gpu_tex_bc1_snapshot(cmd, tex, guest, layout.size, 17, &replacement, &plain_bytes);
        if (rc == 0) {  // 修前沿普通块线性入口；它会再次 CPU 解排每个子资源。
            for (unsigned l = 0; l < LEVELS; l++) for (unsigned a = 0; a < LAYERS; a++)
                CHECK(OK(nvn_gpu_tex_upload_blocklinear(cmd, tex, l, a, &layout, guest, layout.size)),
                      "BC1 plain baseline block-linear fallback");
        }
        CHECK(rc >= 0 && !replacement, "BC1 plain snapshot preserves storage");
        printf("BC1 plain snapshot attempt=%u deswizzle=%u expected=%u\n", attempt, deswizzle_calls, LEVELS * LAYERS);
        CHECK(deswizzle_calls == LEVELS * LAYERS, "BC1 plain snapshot decodes each subresource once");
        if (rc > 0) CHECK(plain_bytes == BYTES, "BC1 plain snapshot keeps tight byte accounting");
        if (replacement) nvn_gpu_tex_release(replacement);
        if (!attempt) {
            nvn_gpu_cmd_abort(cmd);
            continue;
        }
        off = 0;
        for (unsigned l = 0; l < LEVELS; l++) for (unsigned a = 0; a < LAYERS; a++) {
            nvn_gpu_copy_tex_buf(cmd, tex, l, a, NULL, back, off, pitch[l], plane[l]);
            off += plane[l];
        }
        const int ok = OK(nvn_gpu_cmd_commit(cmd, 4, on_done, NULL, &err)) &&
                       OK(nvn_gpu_fence_wait(4, S2A_TEST_FENCE_NS, &err));
        CHECK(ok, "BC1 plain snapshot re-record submit: %s", err.why);
        if (ok) CHECK(!memcmp(buf_cpu(back), blocks, BYTES), "BC1 plain snapshot preserves all mip/layer compressed bytes");
    }
done:
    if (back) nvn_gpu_buf_release(back, NULL, NULL);
    free(guest);
    if (tex) nvn_gpu_tex_release(tex);
    g_dev.bc_decode_mask = old_mask;
    g_dev.core_features.textureCompressionBC = old_bc;
    g_dev.core_features.textureCompressionASTC_LDR = old_astc;
}

extern int bc1_fixture_pack(uint8_t *, const uint8_t *, uint64_t, uint64_t, uint64_t, int);

static void check_bc1_pack(void) {
    enum { ROW = 24, STRIDE = 31, ROWS = 2 };
    uint32_t blocks[ROWS][ROW / 4] = {
        {0x07e0f800, 0xffffffff, 0xf80007e0, 0xaaaaaaaa, 0x12341234, 0x55555555},
        {0x001f07e0, 0xe4e4e4e4, 0x07e007e0, 0, 0x12341234, 0x80000000},
    };
    uint8_t source[1 + STRIDE * (ROWS - 1) + ROW];
    uint8_t output[ROWS * ROW + 1];
    memset(source, 0xff, sizeof source);
    for (unsigned y = 0; y < ROWS; y++) memcpy(source + 1 + y * STRIDE, blocks[y], ROW);
    memset(output, 0x5a, sizeof output);
    CHECK(bc1_fixture_pack(output, source + 1, ROW, ROWS, STRIDE, 1),
          "BC1 direct pack accepts four-color and three-color-without-selector-3 blocks");
    CHECK(!memcmp(output, blocks, sizeof blocks) && output[sizeof blocks] == 0x5a,
          "BC1 direct pack preserves validated bytes and skips source padding");

    blocks[ROWS - 1][ROW / 4 - 1] = 0xc0000000u;
    memcpy(source + 1 + STRIDE, blocks[ROWS - 1], ROW);
    CHECK(!bc1_fixture_pack(output, source + 1, ROW, ROWS, STRIDE, 1),
          "BC1 direct pack rejects transparent tail");
    // 白盒哨兵故意让同一输入不能通过检查，证明已验入口只拷贝。生产快照不会把这种块标成已验。
    CHECK(bc1_fixture_pack(output, source + 1, ROW, ROWS, STRIDE, 0),
          "BC1 checked pack must not classify again");
    CHECK(!memcmp(output, blocks, sizeof blocks) && output[sizeof blocks] == 0x5a,
          "BC1 checked pack preserves supplied bytes");
}

enum { COLD_WIDTH = 35, COLD_HEIGHT = 37, COLD_LEVELS = 6, COLD_LAYERS = 2 };
static _Thread_local int probe_astc;
enum { COLD_OK, COLD_DENY_ASTC, COLD_OOM_ASTC };
static _Thread_local int cold_watch, cold_fault, cold_allocate;
static _Thread_local unsigned cold_created, cold_allocated, cold_destroyed, cold_astc;
static _Thread_local VkImage cold_failed_image;
static _Thread_local VkFormat cold_format;
void bc1_fixture_payload(nvn_gpu_cmd c, nvn_gpu_tex t, nvn_gpu_buf dst);

static int astc_format(VkFormat fmt) {
    return fmt == VK_FORMAT_ASTC_4x4_UNORM_BLOCK || fmt == VK_FORMAT_ASTC_4x4_SRGB_BLOCK;
}

VKAPI_ATTR void VKAPI_CALL __real_vkGetPhysicalDeviceFormatProperties(VkPhysicalDevice, VkFormat, VkFormatProperties *);
VKAPI_ATTR void VKAPI_CALL __wrap_vkGetPhysicalDeviceFormatProperties(VkPhysicalDevice p, VkFormat fmt, VkFormatProperties *props) {
    backend_fixture_format_properties(p, fmt, props);
    if (probe_astc && astc_format(fmt))
        props->optimalTilingFeatures |= VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
}

VKAPI_ATTR VkResult VKAPI_CALL __real_vkGetPhysicalDeviceImageFormatProperties(
    VkPhysicalDevice, VkFormat, VkImageType, VkImageTiling, VkImageUsageFlags, VkImageCreateFlags, VkImageFormatProperties *);
VKAPI_ATTR VkResult VKAPI_CALL __wrap_vkGetPhysicalDeviceImageFormatProperties(
    VkPhysicalDevice p, VkFormat fmt, VkImageType type, VkImageTiling tiling, VkImageUsageFlags usage,
    VkImageCreateFlags flags, VkImageFormatProperties *props) {
    if (probe_astc && astc_format(fmt))
        return __real_vkGetPhysicalDeviceImageFormatProperties(p, VK_FORMAT_R8G8B8A8_UNORM, type, tiling, usage, flags, props);
    return __real_vkGetPhysicalDeviceImageFormatProperties(p, fmt, type, tiling, usage, flags, props);
}

VKAPI_ATTR VkResult VKAPI_CALL __real_vkCreateImage(
    VkDevice, const VkImageCreateInfo *, const VkAllocationCallbacks *, VkImage *);
VKAPI_ATTR VkResult VKAPI_CALL __wrap_vkCreateImage(
    VkDevice d, const VkImageCreateInfo *ci, const VkAllocationCallbacks *a, VkImage *image) {
    VkImageCreateInfo carrier = *ci;
    const int astc = astc_format(ci->format);
    if (astc) {
        // Lavapipe 没有 ASTC LDR；BC3 每块同为 4×4 /16 字节。只用作不透明字节载体。
        if (probe_astc) carrier.format = ci->format == VK_FORMAT_ASTC_4x4_SRGB_BLOCK ?
            VK_FORMAT_BC3_SRGB_BLOCK : VK_FORMAT_BC3_UNORM_BLOCK;
    }
    const int target = cold_watch && ci->extent.width == COLD_WIDTH && ci->extent.height == COLD_HEIGHT &&
        (ci->usage & VK_IMAGE_USAGE_SAMPLED_BIT) && (astc || ci->format == VK_FORMAT_R8G8B8A8_UNORM);
    if (target && astc) {
        cold_astc++;
        if (cold_fault == COLD_DENY_ASTC) return VK_ERROR_FORMAT_NOT_SUPPORTED;
    }
    VkResult rc = __real_vkCreateImage(d, &carrier, a, image);
    if (target && rc == VK_SUCCESS) {
        cold_created++;
        cold_format = ci->format;
        cold_allocate = 1;
        if (astc && cold_fault == COLD_OOM_ASTC) cold_failed_image = *image;
    }
    return rc;
}

VKAPI_ATTR VkResult VKAPI_CALL __real_vkAllocateMemory(VkDevice, const VkMemoryAllocateInfo *,
        const VkAllocationCallbacks *, VkDeviceMemory *);
VKAPI_ATTR VkResult VKAPI_CALL __wrap_vkAllocateMemory(VkDevice d, const VkMemoryAllocateInfo *ai,
        const VkAllocationCallbacks *a, VkDeviceMemory *mem) {
    const int target = cold_allocate;
    cold_allocate = 0;
    if (target && cold_failed_image) return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    VkResult rc = __real_vkAllocateMemory(d, ai, a, mem);
    if (target && rc == VK_SUCCESS) cold_allocated++;
    return rc;
}

VKAPI_ATTR void VKAPI_CALL __real_vkDestroyImage(VkDevice, VkImage, const VkAllocationCallbacks *);
VKAPI_ATTR void VKAPI_CALL __wrap_vkDestroyImage(VkDevice d, VkImage image, const VkAllocationCallbacks *a) {
    if (cold_watch && cold_failed_image == image) {
        cold_failed_image = VK_NULL_HANDLE;
        cold_destroyed++;
    }
    __real_vkDestroyImage(d, image, a);
}

VKAPI_ATTR VkResult VKAPI_CALL __real_vkCreateImageView(VkDevice, const VkImageViewCreateInfo *,
        const VkAllocationCallbacks *, VkImageView *);
VKAPI_ATTR VkResult VKAPI_CALL __wrap_vkCreateImageView(VkDevice d, const VkImageViewCreateInfo *ci,
        const VkAllocationCallbacks *a, VkImageView *view) {
    VkImageViewCreateInfo carrier = *ci;
    if (probe_astc && astc_format(ci->format))
        carrier.format = ci->format == VK_FORMAT_ASTC_4x4_SRGB_BLOCK ? VK_FORMAT_BC3_SRGB_BLOCK : VK_FORMAT_BC3_UNORM_BLOCK;
    return __real_vkCreateImageView(d, &carrier, a, view);
}

static nvn_gpu_pipe sample_pipe(const char *dir, nvn_gpu_shader *shader) {
    nvn_gpu_layout_ent entries[] = {
        { .set = 0, .binding = 0, .cls = NVN_GPU_RES_TEX_SAMP, .access = NVN_GPU_ACC_R, .count = 1, .stages = 1u << NVN_GPU_SH_CS },
        { .set = 0, .binding = 1, .cls = NVN_GPU_RES_SSBO, .access = NVN_GPU_ACC_R, .count = 1, .stages = 1u << NVN_GPU_SH_CS },
        { .set = 0, .binding = 2, .cls = NVN_GPU_RES_SSBO, .access = NVN_GPU_ACC_W, .count = 1, .stages = 1u << NVN_GPU_SH_CS },
    };
    nvn_gpu_layout layout = { .ent = entries, .nent = 3 };
    return mk_cpipe(dir, "samp_at.comp", &layout, shader);
}

static unsigned dim(unsigned size, unsigned level) { return size >> level ? size >> level : 1; }

static void observe_pixel(nvn_gpu_cmd c, nvn_gpu_pipe pipe, nvn_gpu_samp sampler,
                          nvn_gpu_view view, nvn_gpu_buf coords, nvn_gpu_buf pixels) {
    nvn_gpu_binding bindings[] = {
        { .ent = 0, .cls = NVN_GPU_RES_TEX_SAMP, .u.ts = { .view = view, .samp = sampler } },
        { .ent = 1, .cls = NVN_GPU_RES_SSBO, .u.b = { .buf = coords, .len = sizeof(float[2]) } },
        { .ent = 2, .cls = NVN_GPU_RES_SSBO, .u.b = { .buf = pixels, .len = sizeof(float[4]) } },
    };
    nvn_gpu_set_pipe(c, pipe);
    nvn_gpu_bind(c, NVN_GPU_SH_CS, bindings, 3);
    nvn_gpu_dispatch(c, pipe, 1, 1, 1, NULL, 0);
}

static void check_cold(uint64_t signal, uint32_t format, int transparency, int fault, nvn_gpu_pipe pipe, nvn_gpu_samp sampler) {
    const nvn_gpu_tex_desc td = {
        .d = {.target = NVN_TEXTURE_TARGET_2D_ARRAY, .format = format, .width = COLD_WIDTH, .height = COLD_HEIGHT,
              .depth = COLD_LAYERS, .levels = COLD_LEVELS},
        .usage = NVN_GPU_TEX_SAMPLED | NVN_GPU_TEX_CPU_UPLOAD,
    };
    nvn_texlayout layout;
    nvn_tex_layout(&td.d, &layout);
    const uint32_t colors[][2] = {{0x001ff800, 0}, {0x001f07e0, 0xaaaaaaaa}, {0x0000001f, 0}};
    const uint32_t transparent[] = {0x00000000, 3};
    size_t row[COLD_LEVELS], plane[COLD_LEVELS], total = 0;
    for (unsigned l = 0; l < COLD_LEVELS; l++) {
        row[l] = ((dim(COLD_WIDTH, l) + 3) / 4) * 8;
        plane[l] = row[l] * ((dim(COLD_HEIGHT, l) + 3) / 4);
        total += plane[l] * COLD_LAYERS;
    }
    uint8_t *guest = calloc(1, layout.size), *expected = malloc(total);
    nvn_gpu_buf packed = make_buf(total, NVN_GPU_MEM_SHARED, NULL);
    nvn_gpu_buf astc_bytes = make_buf(2 * total, NVN_GPU_MEM_SHARED, NULL);
    nvn_gpu_buf reference_bytes = make_buf(2 * total, NVN_GPU_MEM_SHARED, NULL);
    nvn_gpu_tex tex = NULL, plain = NULL, reference = NULL;
    nvn_gpu_view view = NULL;
    nvn_gpu_buf coords = NULL, pixels = NULL;
    nvn_gpu_err err = {0};
    if (!guest || !expected || !packed || !astc_bytes || !reference_bytes) {
        CHECK(0, "BC1 cold fixture allocation");
        goto done;
    }
    for (unsigned l = 0, at = 0; l < COLD_LEVELS; l++) for (unsigned y = 0; y < COLD_LAYERS; y++) {
        for (unsigned off = 0; off < plane[l]; off += 8)
            memcpy(expected + at + off, colors[(l + y + off / 8) % 3], sizeof colors[0]);
        if (transparency && l == COLD_LEVELS - 1 && y == COLD_LAYERS - 1) memcpy(expected + at, transparent, sizeof transparent);
        CHECK(!nvn_swizzle(&td.d, l, y, expected + at, row[l], guest), "cold source mip/layer packing");
        at += plane[l];
    }

    nvn_gpu_cmd c = begin_cmd();
    uint64_t plain_bytes = 0;
    cold_created = cold_allocated = cold_destroyed = cold_astc = 0;
    cold_failed_image = VK_NULL_HANDLE;
    cold_format = VK_FORMAT_UNDEFINED;
    cold_fault = fault;
    cold_watch = 1;
    int result = nvn_gpu_tex_create_bc1_snapshot(c, &td, guest, layout.size, 1, &tex, &plain_bytes, &err);
    cold_watch = 0;
    CHECK(result == 1 && tex, "BC1 cold create/record rc=%d %s", result, err.why);
    const int use_astc = !transparency && fault == COLD_OK;
    CHECK(cold_created == 1u + (fault == COLD_OOM_ASTC) && cold_allocated == 1 &&
          cold_destroyed == (unsigned)(fault == COLD_OOM_ASTC), "BC1 cold one successful backing");
    CHECK(cold_astc == (unsigned)!transparency && astc_format(cold_format) == use_astc &&
          plain_bytes == (use_astc ? 0 : total), "BC1 cold selects exact alpha format");
    if (result != 1 || !tex || astc_format(cold_format) != use_astc) {
        nvn_gpu_cmd_abort(c);
        goto done;
    }
    if (transparency && format == NVN_FORMAT_RGBA_DXT1) {
        nvn_gpu_cmd_abort(c);
        c = begin_cmd();
        nvn_gpu_tex replacement = NULL;
        cold_watch = 1;
        CHECK(nvn_gpu_tex_bc1_snapshot(c, tex, guest, layout.size, 2, &replacement, &plain_bytes) == 1 &&
              !replacement && plain_bytes == total && cold_created == 1, "BC1 cold abort retry preserves sole backing");
        cold_watch = 0;
        if (replacement) nvn_gpu_tex_release(replacement);
    }
    for (unsigned l = 0, at = 0; l < COLD_LEVELS; l++) for (unsigned y = 0; y < COLD_LAYERS; y++) {
        nvn_gpu_copy_tex_buf(c, tex, l, y, NULL, packed, at, row[l], plane[l]);
        at += plane[l];
    }
    if (use_astc) {
        bc1_fixture_payload(c, tex, astc_bytes);
        CHECK(OK(nvn_gpu_tex_create(&td, &plain, &err)) && plain, "reference plain create");
        uint64_t ref_plain;
        if (plain) {
            CHECK(nvn_gpu_tex_bc1_snapshot(c, plain, guest, layout.size, 2, &reference, &ref_plain) == 1 &&
                  reference, "hot route reference ASTC encode");
            if (reference) bc1_fixture_payload(c, reference, reference_bytes);
        }
    } else if (transparency) {
        view_t v = {.set_target = 1, .target = NVN_TEXTURE_TARGET_2D, .set_levels = 1, .base_level = COLD_LEVELS - 1,
                    .nlevels = 1, .set_layers = 1, .min_layer = COLD_LAYERS - 1, .nlayers = 1};
        const float uv[2] = {0.5f, 0.5f};
        coords = make_buf(sizeof uv, NVN_GPU_MEM_SHARED, uv);
        pixels = make_buf(16, NVN_GPU_MEM_SHARED, NULL);
        CHECK(OK(nvn_gpu_view_create(tex, &v, &view, &err)) && view && coords && pixels, "cold punch-through view");
        if (view && coords && pixels) observe_pixel(c, pipe, sampler, view, coords, pixels);
    }
    const int submitted = OK(nvn_gpu_cmd_commit(c, signal, on_done, NULL, &err)) &&
                          OK(nvn_gpu_fence_wait(signal, S2A_TEST_FENCE_NS, &err));
    CHECK(submitted, "BC1 cold submit: %s", err.why);
    if (submitted) {
        CHECK(!memcmp(buf_cpu(packed), expected, total), "BC1 cold compressed shadow byte parity");
        if (use_astc && reference) CHECK(!memcmp(buf_cpu(astc_bytes), buf_cpu(reference_bytes), 2 * total),
                                          "BC1 cold ASTC block byte parity against old route");
        if (pixels && view) {
            const float zero[4] = {0};
            CHECK(!memcmp(buf_cpu(pixels), zero, sizeof zero), "BC1 cold punch-through alpha sample");
        }
    }
    printf("BC1 cold fmt=%#x transparency=%d fault=%d creates=%u allocs=%u failed-destroy=%u bytes=%zu\n",
           format, transparency, fault, cold_created, cold_allocated, cold_destroyed, total);
done:
    if (view) nvn_gpu_view_release(view);
    if (pixels) nvn_gpu_buf_release(pixels, NULL, NULL);
    if (coords) nvn_gpu_buf_release(coords, NULL, NULL);
    if (packed) nvn_gpu_buf_release(packed, NULL, NULL);
    if (astc_bytes) nvn_gpu_buf_release(astc_bytes, NULL, NULL);
    if (reference_bytes) nvn_gpu_buf_release(reference_bytes, NULL, NULL);
    if (tex) nvn_gpu_tex_release(tex);
    if (plain) nvn_gpu_tex_release(plain);
    if (reference) nvn_gpu_tex_release(reference);
    free(guest);
    free(expected);
}

static int run_cold(const char *shaders) {
    char why[256] = {0};
    if (s2a_vk_device_create(&g_dev, why, sizeof why)) {
        fprintf(stderr, "BC1 cold fixture device: %s\n", why);
        return 2;
    }
    probe_astc = !g_dev.core_features.textureCompressionASTC_LDR;
    g_dev.core_features.textureCompressionASTC_LDR = VK_TRUE;
    g_dev.core_features.textureCompressionBC = VK_FALSE;
    g_dev.bc_decode_mask |= (1u << (NVN_FORMAT_RGBA_DXT1 - NVN_FORMAT_RGB_DXT1)) |
                            (1u << (NVN_FORMAT_RGBA_DXT1_SRGB - NVN_FORMAT_RGB_DXT1));
    cold_fixture = 1;
    g_desc.host_device = &g_dev;
    g_desc.app_label = "bc1-cold-create";
    if (!open_backend()) return 2;
    nvn_gpu_shader shader = NULL;
    nvn_gpu_pipe pipe = sample_pipe(shaders, &shader);
    nvn_gpu_samp sampler = NULL;
    samp_par sp = {0};
    nvn_gpu_err err = {0};
    CHECK(pipe && OK(nvn_gpu_samp_create(&sp, &sampler, &err)) && sampler, "cold fixture sampling pipeline");
    static const struct { uint32_t format; int transparency, fault; } cases[] = {
        {NVN_FORMAT_RGBA_DXT1, 0, COLD_OK},
        {NVN_FORMAT_RGBA_DXT1_SRGB, 0, COLD_OK},
        {NVN_FORMAT_RGBA_DXT1, 1, COLD_OK},
        {NVN_FORMAT_RGBA_DXT1_SRGB, 1, COLD_OK},
        {NVN_FORMAT_RGBA_DXT1, 0, COLD_DENY_ASTC},
        {NVN_FORMAT_RGBA_DXT1, 0, COLD_OOM_ASTC},
    };
    if (sampler && pipe) {
        for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++)
            check_cold(i + 1, cases[i].format, cases[i].transparency, cases[i].fault, pipe, sampler);
    }
    if (sampler) nvn_gpu_samp_release(sampler);
    if (shader) nvn_gpu_shader_release(shader);
    CHECK(OK(nvn_gpu_close(5000000000ull, &err)), "BC1 cold fixture close: %s", err.why);
    CHECK(!s2a_vk_device_destroy(&g_dev, 1), "BC1 cold fixture device destroy");
    printf("BC1 cold cases=%zu failures=%d carrier=%d\n", sizeof cases / sizeof cases[0], g_fail, probe_astc);
    return g_fail ? 1 : 0;
}

int main(int argc, char **argv) {
    if (argc == 3 && !strcmp(argv[1], "--cold")) return run_cold(argv[2]);
    if (argc != 1 && argc != 2) return 2;
    check_bc1_pack();
    if (argc == 2 && !strcmp(argv[1], "--pack-only")) {
        printf("BC1 CPU pack failures=%d\n", g_fail);
        return g_fail ? 1 : 0;
    }
    char why[256];
    if (s2a_vk_device_create(&g_dev, why, sizeof why)) {
        fprintf(stderr, "BC1 ASTC fixture device: %s\n", why);
        return 2;
    }
    printf("device: %s ASTC_LDR=%d\n", g_dev.properties.deviceName, g_dev.core_features.textureCompressionASTC_LDR);
    g_desc.host_device = &g_dev;
    g_desc.app_label = "bc1-astc-encoder";
    if (!check_snapshot_caps()) return 2;
    bc_timing = 1;
    if (!open_backend()) return 2;

    const uint32_t cs = 1u << NVN_GPU_SH_CS;
    const nvn_gpu_layout_ent entries[] = {
        {.binding = 0, .cls = NVN_GPU_RES_SSBO, .access = NVN_GPU_ACC_R, .count = 1, .stages = cs},
        {.binding = 1, .cls = NVN_GPU_RES_SSBO, .access = NVN_GPU_ACC_RW, .count = 1, .stages = cs},
    };
    const nvn_gpu_layout layout = {.ent = entries, .nent = 2, .push_bytes = 4};
    nvn_gpu_err pipe_err = {0};
    nvn_gpu_shader shader = NULL;
    nvn_gpu_shader_src src = {
        .stage = NVN_GPU_SH_CS, .kind = NVN_GPU_BLOB_SPIRV, .entry = "main",
        .blob = nvk_bc1_astc_spv, .bytes = sizeof nvk_bc1_astc_spv, .layout = &layout,
    };
    if (argc == 2) {
        shader = load_one_shader(argv[1], "encode.comp", NVN_GPU_SH_CS, &layout);
    } else {
        CHECK(OK(nvn_gpu_shader_load(&src, &shader, &pipe_err)), "BC1 shader: %s", pipe_err.why);
    }
    if (!shader) return 2;
    nvn_gpu_pipe pipe = NULL;
    const nvn_gpu_stage_desc stage = {.sh = shader};
    CHECK(OK(nvn_gpu_cpipe_get(&stage, NVN_GPU_PIPE_SYNC, &pipe, &pipe_err)), "BC1 pipeline: %s", pipe_err.why);
    if (!pipe) return 2;

    fill_opaque();
    CHECK(nvn_bc_decode(NVN_FORMAT_RGBA_DXT1, (const uint8_t *)source, BLOCK_X * 8,
                        WIDTH, HEIGHT, expected, WIDTH * 4) == 0, "BC1 reference decoding");
    nvn_gpu_buf in = make_buf(sizeof source, NVN_GPU_MEM_SHARED, source);
    nvn_gpu_buf out = make_buf((BLOCKS + 1) * 16, NVN_GPU_MEM_SHARED, NULL);
    if (!in || !out) return 2;
    memset(buf_cpu(out), 0, (BLOCKS + 1) * 16);
    if (!encode(pipe, BLOCKS, in, out, 1)) return 2;
    const uint8_t *data = buf_cpu(out);
    CHECK(*(const uint32_t *)data == 0, "Opaque aggregate must allow ASTC publication");
    sample_comparison(data + 16, ASTCENC_PRF_LDR);
    sample_comparison(data + 16, ASTCENC_PRF_LDR_SRGB);

    // 同一图像的最后一个块才含透明索引。检测位须汇总全部工作组。
    uint32_t *words = (uint32_t *)buf_cpu(in);
    words[2 * BLOCKS - 2] = 0xf80007e0u;
    words[2 * BLOCKS - 1] = 0xc0000000u;
    memset(buf_cpu(out), 0, (BLOCKS + 1) * 16);
    if (!encode(pipe, BLOCKS, in, out, 2)) return 2;
    CHECK(*(const uint32_t *)data == 1, "BC1 transparent block must mark the texture for RGBA8");

    transparent_fallback();
    plain_snapshot();

    nvn_gpu_buf_release(out, NULL, NULL);
    nvn_gpu_buf_release(in, NULL, NULL);
    nvn_gpu_shader_release(shader);
    nvn_gpu_err err = {0};
    CHECK(OK(nvn_gpu_close(5000000000ull, &err)), "BC1 ASTC fixture close: %s", err.why);
    CHECK(!s2a_vk_device_destroy(&g_dev, 1), "BC1 ASTC fixture device destroy");
    printf("BC1 ASTC shader failures=%d\n", g_fail);
    return g_fail ? 1 : 0;
}
