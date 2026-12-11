// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
#define main backend_fixture_main
#define nvn_plat_flag backend_fixture_flag
#include "t_backend_vk.c"
#undef nvn_plat_flag
#undef main

#define S2A_FEEDBACK_OBSERVER_FB_ONLY
#include "feedback_observer.h"
#undef S2A_FEEDBACK_OBSERVER_FB_ONLY

static int ordinary;
static unsigned fb_creates, imageless_creates;
static VkImageUsageFlags attachment_usage[9];
static VkImageCreateFlags attachment_flags[9];
static uint32_t attachment_formats[9], attachment_layers[9], attachment_count;
static uint64_t signal_value;
static pthread_mutex_t trace_mu = PTHREAD_MUTEX_INITIALIZER;
static struct observed_framebuffer trace_fbs[2];
static VkImageView trace_begins[2];
static unsigned trace_creates, trace_count;
static int trace_on;

int fixture_pending_fb(nvn_gpu_cmd cmd);
unsigned fixture_pass_reopens(nvn_gpu_cmd cmd);
void fixture_forget_image_metadata(nvn_gpu_tex tex);
int fixture_wsi_targets(nvn_gpu_tex first, nvn_gpu_tex second);
uint64_t nvn_vk_dbg_dq_recs(void);

int nvn_plat_flag(const char *name, int dflt) {
    if (ordinary && !strcmp(name, "nvk_imageless_fb")) return 0;
    return backend_fixture_flag(name, dflt);
}

VKAPI_ATTR VkResult VKAPI_CALL __real_vkCreateFramebuffer(VkDevice, const VkFramebufferCreateInfo *,
                                                          const VkAllocationCallbacks *, VkFramebuffer *);
VKAPI_ATTR VkResult VKAPI_CALL __wrap_vkCreateFramebuffer(VkDevice dev, const VkFramebufferCreateInfo *ci,
                                                          const VkAllocationCallbacks *allocator, VkFramebuffer *out) {
    VkResult rc = __real_vkCreateFramebuffer(dev, ci, allocator, out);
    if (rc == VK_SUCCESS) {
        pthread_mutex_lock(&trace_mu);
        if (trace_on) {
            CHECK(trace_creates < 2, "trace framebuffer capacity");
            if (trace_creates < 2)
                CHECK(observed_fb_create(&trace_fbs[trace_creates++], ci, *out), "observe framebuffer creation");
        }
        pthread_mutex_unlock(&trace_mu);
        fb_creates++;
        if (ci->flags & VK_FRAMEBUFFER_CREATE_IMAGELESS_BIT_KHR) {
            imageless_creates++;
            const VkFramebufferAttachmentsCreateInfoKHR *chain = ci->pNext;
            CHECK(chain && chain->attachmentImageInfoCount <= 9, "imageless framebuffer creation metadata");
            if (chain && chain->attachmentImageInfoCount <= 9) {
                attachment_count = chain->attachmentImageInfoCount;
                for (uint32_t i = 0; i < attachment_count; i++) {
                    const VkFramebufferAttachmentImageInfoKHR *a = &chain->pAttachmentImageInfos[i];
                    attachment_usage[i] = a->usage;
                    attachment_flags[i] = a->flags;
                    attachment_formats[i] = a->viewFormatCount;
                    attachment_layers[i] = a->layerCount;
                }
            }
        }
    }
    return rc;
}

extern __typeof__(vkCmdBeginRenderPass) __real_vkCmdBeginRenderPass;
VKAPI_ATTR void VKAPI_CALL __wrap_vkCmdBeginRenderPass(VkCommandBuffer cmd,
                                                       const VkRenderPassBeginInfo *p, VkSubpassContents contents) {
    pthread_mutex_lock(&trace_mu);
    if (trace_on) {
        unsigned f = 0;
        while (f < trace_creates && trace_fbs[f].fb != p->framebuffer) f++;
        const int known = f < trace_creates && observed_fb_begin(&trace_fbs[f], p);
        CHECK(known && trace_fbs[f].n == 1 && trace_count < 2, "observe framebuffer begin");
        if (known && trace_fbs[f].n == 1 && trace_count < 2) trace_begins[trace_count++] = trace_fbs[f].views[0];
    }
    pthread_mutex_unlock(&trace_mu);
    __real_vkCmdBeginRenderPass(cmd, p, contents);
}

extern __typeof__(vkGetDeviceProcAddr) __real_vkGetDeviceProcAddr;
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL __wrap_vkGetDeviceProcAddr(VkDevice device, const char *name) {
    PFN_vkVoidFunction result = __real_vkGetDeviceProcAddr(device, name);
    if (result && !strcmp(name, "vkCmdBeginRenderPass")) return (PFN_vkVoidFunction)__wrap_vkCmdBeginRenderPass;
    return result;
}

enum { IMAGE_W = 32, IMAGE_H = 24, MIP = 1, LAYER = 2, W = IMAGE_W >> MIP, H = IMAGE_H >> MIP,
       PITCH = W * 4, PLANE = PITCH * H };

static int finish_cmd(nvn_gpu_cmd cmd) {
    nvn_gpu_err err = {0};
    const uint64_t signal = ++signal_value;
    const int ok = OK(nvn_gpu_cmd_commit(cmd, signal, NULL, NULL, &err)) &&
                   OK(nvn_gpu_fence_wait(signal, S2A_TEST_FENCE_NS, &err));
    CHECK(ok, "imageless submit: %s", err.why);
    return ok;
}

static void check_views(void) {
    const nvn_gpu_tex_desc td = {
        .d = {.target = NVN_TEXTURE_TARGET_2D_ARRAY, .format = NVN_FORMAT_RGBA8,
              .width = IMAGE_W, .height = IMAGE_H, .depth = 4, .levels = 3},
        .usage = NVN_GPU_TEX_RENDER | NVN_GPU_TEX_SAMPLED,
    };
    const view_t vd = {.set_target = 1, .target = NVN_TEXTURE_TARGET_2D,
                       .set_levels = 1, .base_level = MIP, .nlevels = 1,
                       .set_layers = 1, .min_layer = LAYER, .nlayers = 1};
    nvn_gpu_tex tex[2] = {0};
    nvn_gpu_view view[2] = {0};
    nvn_gpu_buf pixels = make_buf(PLANE * 2, NVN_GPU_MEM_SHARED, NULL);
    nvn_gpu_err err = {0};
    if (!pixels) goto done;
    for (unsigned i = 0; i < 2; i++) {
        CHECK(OK(nvn_gpu_tex_create(&td, &tex[i], &err)), "imageless texture: %s", err.why);
        if (!tex[i]) goto done;
        CHECK(OK(nvn_gpu_view_create(tex[i], &vd, &view[i], &err)), "imageless view: %s", err.why);
        if (!view[i]) goto done;
    }
    nvn_gpu_cmd cmd = begin_cmd();
    const unsigned start = fb_creates, start_imageless = imageless_creates;
    pthread_mutex_lock(&trace_mu);
    trace_on = 1;
    pthread_mutex_unlock(&trace_mu);
    for (unsigned i = 0; i < 2; i++) {
        nvn_gpu_pass_desc pass = {.w = W, .h = H, .layers = 1, .ncolor = 1};
        pass.color[0] = (nvn_gpu_att){.view = view[i], .load = NVN_GPU_LOAD_CLEAR, .store = NVN_GPU_STORE_STORE};
        pass.color[0].clear.f[i] = 1.0f;
        pass.color[0].clear.f[3] = 1.0f;
        nvn_gpu_pass_begin(cmd, &pass);
        nvn_gpu_pass_end(cmd);
        nvn_gpu_copy_tex_buf(cmd, tex[i], MIP, LAYER, NULL, pixels, i * PLANE, PITCH, PLANE);
    }
    const unsigned made = fb_creates - start, imageless = imageless_creates - start_imageless;
    printf("FB same shape distinct views creates=%u imageless=%u\n", made, imageless);
    CHECK(made == (ordinary ? 2u : 1u) && imageless == (ordinary ? 0u : 1u),
          "same-shape views share one imageless framebuffer");
    if (!ordinary && imageless) CHECK(attachment_layers[0] == 1, "single view exposes one layer from a four-layer image");
    const int finished = finish_cmd(cmd);
    pthread_mutex_lock(&trace_mu);
    trace_on = 0;
    if (finished)
        CHECK(trace_count == 2 && trace_begins[0] && trace_begins[1] && trace_begins[0] != trace_begins[1],
              "framebuffer observer sees both distinct begin attachments");
    pthread_mutex_unlock(&trace_mu);
    if (finished) {
        const uint8_t expected[2][4] = {{255, 0, 0, 255}, {0, 255, 0, 255}};
        unsigned bad = 0;
        for (unsigned i = 0; i < 2; i++)
            for (unsigned j = 0; j < PLANE; j += 4)
                bad += memcmp(buf_cpu(pixels) + i * PLANE + j, expected[i], 4) != 0;
        CHECK(!bad, "actual mip/layer attachment pixels wrong=%u", bad);
    }
done:
    if (pixels) nvn_gpu_buf_release(pixels, NULL, NULL);
    const uint64_t scans = nvn_vk_dbg_view_stat(6);
    for (unsigned i = 0; i < 2; i++) {
        if (view[i]) nvn_gpu_view_release(view[i]);
        if (tex[i]) nvn_gpu_tex_release(tex[i]);
    }
    if (!ordinary && !g_fail) {
        CHECK(nvn_vk_dbg_view_stat(2) == 1 && nvn_vk_dbg_view_stat(6) == scans,
              "imageless framebuffer outlives its views without scanning the cache");
    }
}

static void check_pending_and_reopen(void) {
    nvn_gpu_tex tex = make_tex(64, 64, NVN_FORMAT_RGBA8, NVN_GPU_TEX_RENDER);
    nvn_gpu_buf pixels = make_buf(64 * 64 * 4, NVN_GPU_MEM_SHARED, NULL);
    nvn_gpu_view view = NULL;
    nvn_gpu_err err = {0};
    if (!tex || !pixels) goto done;
    CHECK(OK(nvn_gpu_view_create(tex, NULL, &view, &err)), "deferred attachment view: %s", err.why);
    if (!view) goto done;
    nvn_gpu_cmd cmd = begin_cmd();
    nvn_gpu_pass_desc p = {.w = 64, .h = 64, .layers = 1, .ncolor = 1};
    p.color[0] = (nvn_gpu_att){.view = view, .load = NVN_GPU_LOAD_CLEAR, .store = NVN_GPU_STORE_STORE};
    nvn_gpu_pass_begin(cmd, &p);
    nvn_gpu_pass_end(cmd);
    p.color[0].load = NVN_GPU_LOAD_LOAD;
    p.area_w = p.area_h = 8;
    nvn_gpu_pass_begin(cmd, &p);
    const int pending = fixture_pending_fb(cmd);
    CHECK(pending == 1, "deferred begin preserved its own attachment array");
    if (pending != 1) { nvn_gpu_cmd_abort(cmd); goto done; }
    nvn_gpu_clear clear = {.color = 0, .color_mask = 15, .w = 1, .h = 1, .value.f = {1, 0, 0, 1}};
    nvn_gpu_clear_rect(cmd, &clear);
    CHECK(!fixture_pending_fb(cmd), "first clear materialized the deferred pass");
    clear.x = clear.y = 60;
    clear.value.f[0] = 0;
    clear.value.f[1] = 1;
    nvn_gpu_clear_rect(cmd, &clear);
    CHECK(fixture_pass_reopens(cmd) == 1, "clear outside the render area reopened the pass once");
    nvn_gpu_pass_end(cmd);
    nvn_gpu_copy_tex_buf(cmd, tex, 0, 0, NULL, pixels, 0, 64 * 4, 64 * 64 * 4);
    if (finish_cmd(cmd)) {
        const uint8_t red[] = {255, 0, 0, 255}, green[] = {0, 255, 0, 255};
        CHECK(!memcmp(buf_cpu(pixels), red, 4) && !memcmp(buf_cpu(pixels) + (60 * 64 + 60) * 4, green, 4),
              "deferred and reopened passes used the expected attachment");
    }
done:
    if (view) nvn_gpu_view_release(view);
    if (tex) nvn_gpu_tex_release(tex);
    if (pixels) nvn_gpu_buf_release(pixels, NULL, NULL);
}

static void check_mixed_metadata(void) {
    nvn_gpu_tex tex[2] = {0};
    nvn_gpu_view view[2] = {0};
    nvn_gpu_err err = {0};
    nvn_gpu_tex_desc td = {
        .d = {.target = NVN_TEXTURE_TARGET_2D, .format = NVN_FORMAT_RGBA8, .width = 16, .height = 16},
        .usage = NVN_GPU_TEX_RENDER | NVN_GPU_TEX_SAMPLED | NVN_GPU_TEX_VIEW_FMT | NVN_GPU_TEX_RT_FORMAT_LIST,
    };
    CHECK(OK(nvn_gpu_tex_create(&td, &tex[0], &err)), "mutable format-list texture: %s", err.why);
    td.usage = NVN_GPU_TEX_RENDER | NVN_GPU_TEX_SAMPLED;
    CHECK(OK(nvn_gpu_tex_create(&td, &tex[1], &err)), "plain second texture: %s", err.why);
    if (!tex[0] || !tex[1]) goto done;
    const view_t vd = {.set_format = 1, .format = NVN_FORMAT_RGBA8_SRGB};
    CHECK(OK(nvn_gpu_view_create_color_attachment(tex[0], &vd, &view[0], &err)), "sRGB attachment view: %s", err.why);
    CHECK(OK(nvn_gpu_view_create(tex[1], NULL, &view[1], &err)), "plain attachment view: %s", err.why);
    if (!view[0] || !view[1]) goto done;
    nvn_gpu_pass_desc p = {.w = 16, .h = 16, .layers = 1, .ncolor = 2};
    for (unsigned i = 0; i < 2; i++)
        p.color[i] = (nvn_gpu_att){.view = view[i], .load = NVN_GPU_LOAD_CLEAR, .store = NVN_GPU_STORE_STORE};
    nvn_gpu_cmd cmd = begin_cmd();
    nvn_gpu_pass_begin(cmd, &p);
    if (!ordinary) {
        CHECK(attachment_count == 2 && attachment_usage[0] == VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT &&
              (attachment_usage[1] & VK_IMAGE_USAGE_SAMPLED_BIT), "each attachment keeps its own effective view usage");
        CHECK(attachment_formats[0] == 2 && attachment_formats[1] == 1 &&
              (attachment_flags[0] & VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT), "full mutable format list and plain attachment format");
    }
    nvn_gpu_pass_end(cmd);
    finish_cmd(cmd);

    // 交换链等没有 VkImageCreateInfo 元数据，复用普通 FB 兼容路径。
    fixture_forget_image_metadata(tex[0]);
    const unsigned before = fb_creates, before_imageless = imageless_creates;
    cmd = begin_cmd();
    nvn_gpu_pass_begin(cmd, &p);
    nvn_gpu_pass_end(cmd);
    CHECK(fb_creates - before == (ordinary ? 0u : 1u) && imageless_creates == before_imageless,
          "one attachment with unknown creation metadata selects an ordinary framebuffer");
    finish_cmd(cmd);
done:
    for (unsigned i = 0; i < 2; i++) {
        if (view[i]) nvn_gpu_view_release(view[i]);
        if (tex[i]) nvn_gpu_tex_release(tex[i]);
    }
}

static void check_wsi_targets(void) {
    // 用真 Vulkan 图作取得的交换链图替身，走同一个呈现目标创建与销毁入口。
    nvn_gpu_tex first = make_tex(16, 16, NVN_FORMAT_RGBA8, NVN_GPU_TEX_RENDER);
    nvn_gpu_tex second = make_tex(16, 16, NVN_FORMAT_RGBA8, NVN_GPU_TEX_RENDER);
    if (first && second) {
        const unsigned before = fb_creates, before_imageless = imageless_creates;
        CHECK(fixture_wsi_targets(first, second), "WSI present target setup and reuse");
        CHECK(fb_creates - before == 2 && imageless_creates == before_imageless,
              "WSI keeps one ordinary framebuffer per acquired image");
    }
    if (first) nvn_gpu_tex_release(first);
    if (second) nvn_gpu_tex_release(second);
}

static void check_layered_variants(void) {
    const nvn_gpu_tex_desc td = {
        .d = {.target = NVN_TEXTURE_TARGET_2D_ARRAY, .format = NVN_FORMAT_RGBA8,
              .width = 16, .height = 16, .depth = 6, .levels = 2},
        .usage = NVN_GPU_TEX_RENDER,
    };
    const view_t vd = {.set_levels = 1, .base_level = 1, .nlevels = 1,
                       .set_layers = 1, .min_layer = 1, .nlayers = 3};
    nvn_gpu_tex tex = NULL;
    nvn_gpu_view view = NULL;
    nvn_gpu_err err = {0};
    CHECK(OK(nvn_gpu_tex_create(&td, &tex, &err)), "layered texture: %s", err.why);
    if (!tex) return;
    CHECK(OK(nvn_gpu_view_create(tex, &vd, &view, &err)), "layered view: %s", err.why);
    if (view) {
        const uint32_t sizes[] = {2, 3, 2};
        const unsigned before = fb_creates;
        nvn_gpu_cmd cmd = begin_cmd();
        for (unsigned i = 0; i < 3; i++) {
            nvn_gpu_pass_desc p = {.w = 8, .h = 8, .layers = sizes[i], .ncolor = 1};
            p.color[0] = (nvn_gpu_att){.view = view, .load = NVN_GPU_LOAD_CLEAR, .store = NVN_GPU_STORE_STORE};
            nvn_gpu_pass_begin(cmd, &p);
            nvn_gpu_pass_end(cmd);
        }
        CHECK(fb_creates - before == 2, "same source can keep multiple attachment layer ranges live");
        finish_cmd(cmd);
        nvn_gpu_view_release(view);
    }
    nvn_gpu_tex_release(tex);
}

int main(int argc, char **argv) {
    if (argc > 2 || (argc == 2 && strcmp(argv[1], "--ordinary"))) return 2;
    ordinary = argc == 2;
    char why[256] = {0};
    if (s2a_vk_device_create(&g_dev, why, sizeof why)) {
        fprintf(stderr, "create imageless fixture device: %s\n", why);
        return 2;
    }
    g_desc.host_device = &g_dev;
    g_desc.app_label = "imageless-fb";
    g_fbdrop_flag = -2;  // 正控用生产缺省。
    if (!open_backend()) return 2;
    CHECK(g_dev.imageless_framebuffer_enabled, "test device supports and enables imagelessFramebuffer");
    check_views();
    check_pending_and_reopen();
    check_mixed_metadata();
    check_wsi_targets();
    check_layered_variants();
    const uint64_t recorded = nvn_vk_dbg_dq_recs();
    CHECK(getenv("S2A_TEST_NVK_DQ") ? recorded > 0 : recorded == 0, "DQ fixture reached expected recording path");
    printf("FB delayed/reopen, format list and usage, metadata and WSI fallback, layered variants; DQ records=%llu\n",
           (unsigned long long)recorded);
    nvn_gpu_err err = {0};
    CHECK(OK(nvn_gpu_close(5000000000ull, &err)), "close imageless fixture: %s", err.why);
    if (!g_fail) {
        const int opened = open_backend();
        CHECK(opened, "reopen backend for the C197 cache fixture");
        if (opened) {
            c197_pass_cache(!ordinary && g_dev.imageless_framebuffer_enabled);
            CHECK(OK(nvn_gpu_close(5000000000ull, &err)), "close C197 cache fixture: %s", err.why);
        }
    }
    if (c201_open_backend()) {
        c201_fb_scan(0);
        c201_fb_scan(1);
        CHECK(OK(nvn_gpu_close(5000000000ull, &err)), "close ordinary FB reverse index fixture: %s", err.why);
    } else CHECK(0, "reopen backend for ordinary FB reverse index fixture");
    CHECK(!s2a_vk_device_destroy(&g_dev, 1), "destroy imageless fixture device");
    printf("imageless framebuffer fixture failures=%d\n", g_fail);
    return g_fail ? 1 : 0;
}
