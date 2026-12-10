// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// 直接核对反馈规划的访问次数和拒绝时的命令状态。驱动、实际拆通道及像素由 feedback-image / feedback-read 覆盖。
#include <stdint.h>
#include <stdio.h>

static struct {
    unsigned add, overlap, writes, restart, fail_alloc;
    uint16_t restart_mask;
} probe;

// standalone/feedback-prepare.sh 在临时源码中给这几个静态函数加计数。
#include "backend_vulkan.c"

static unsigned failures;
#define CHECK(want, x) do { if (!(x)) { fprintf(stderr, "FAIL %s\n", want); failures++; } } while (0)

void nvn_plat_log(int level, const char *component, const char *text) {
    (void)level; (void)component; (void)text;
}
int nvn_plat_flag(const char *name, int fallback) { (void)name; return fallback; }
void nvn_plat_safepoint(void) {}

static void reinit(struct nvn_gpu_cmd_s *c, struct nvn_gpu_pipe_s *p) {
    memset(&probe, 0, sizeof probe);
    memset(c, 0, sizeof *c);
    memset(p, 0, sizeof *p);
    c->pipe = p;
    c->feedback_on = c->feedback_read_on = c->in_pass = 1;
    c->pass_layers = 1;
    nvn_unimpl_reset();
}

static void bind_fixture(struct nvn_gpu_cmd_s *c, nvn_gpu_layout_ent *layout,
                         const nvn_gpu_binding *binds, uint32_t n) {
    c->pipe->stage_ents[NVN_GPU_SH_FS] = layout;
    c->pipe->stage_nent[NVN_GPU_SH_FS] = c->nbinds[NVN_GPU_SH_FS] = n;
    for (uint32_t i = 0; i < n; i++) c->binds[NVN_GPU_SH_FS][i].b = binds[i];
}

static void cheap_paths(struct nvn_gpu_cmd_s *c, struct nvn_gpu_pipe_s *p, nvn_gpu_view view) {
    nvn_gpu_layout_ent layout[] = {
        {.cls=NVN_GPU_RES_UBO}, {.cls=NVN_GPU_RES_SSBO}, {.cls=NVN_GPU_RES_SAMP},
        {.cls=NVN_GPU_RES_TBUF}, {.cls=NVN_GPU_RES_TEX},
    };
    const nvn_gpu_binding binds[] = {
        {.ent=0, .cls=NVN_GPU_RES_UBO}, {.ent=1, .cls=NVN_GPU_RES_SSBO}, {.ent=2, .cls=NVN_GPU_RES_SAMP},
        {.ent=3, .cls=NVN_GPU_RES_TBUF}, {.ent=4, .cls=NVN_GPU_RES_TEX}, // 空纹理
    };
    reinit(c, p);
    bind_fixture(c, layout, binds, 5);
    c->pass_desc.ncolor = 1;
    c->pass_desc.color[0].view = view;
    CHECK("non-images draw stays accepted", feedback_prepare(c, 0) == 1);
    printf("non-images add=%u overlap=%u writes=%u\n", probe.add, probe.overlap, probe.writes);
    CHECK("non-images never reach feedback_add", !probe.add && !probe.overlap && !probe.writes);

    reinit(c, p);
    const nvn_gpu_binding sample = {.cls=NVN_GPU_RES_TEX, .u.view=view};
    nvn_gpu_layout_ent sample_layout[] = {{.cls=NVN_GPU_RES_TEX}, {.cls=NVN_GPU_RES_TEX}};
    bind_fixture(c, sample_layout, &sample, 1);
    p->stage_nent[NVN_GPU_SH_FS] = 2;
    void *objects[] = {view};
    struct nvn_gpu_pool_table_s table = {.kind=NVN_GPU_POOL_IMAGE, .objects=objects};
    c->pool_binds[NVN_GPU_SH_FS][1] = &table;
    c->pool_active = 1;
    CHECK("no attachments draw stays accepted", feedback_prepare(c, 0) == 1);
    printf("no-attachments add=%u overlap=%u writes=%u\n", probe.add, probe.overlap, probe.writes);
    CHECK("no attachments skip explicit and whole pool bindings", !probe.add && !probe.overlap && !probe.writes);
}

static void bloom_slots(struct nvn_gpu_cmd_s *c, struct nvn_gpu_pipe_s *p, struct nvn_gpu_view_s *views) {
    nvn_gpu_view view = &views[0];
    const char *slots[] = {"color Bloom reaches exact overlap", "depth Bloom reaches exact overlap",
                           "stencil Bloom reaches exact overlap"};
    for (unsigned k = 0; k < 3; k++) {
        reinit(c, p);
        nvn_gpu_view attachment = k == 0 ? &views[0] : &views[k + 1];
        const nvn_gpu_binding sample = {.cls=NVN_GPU_RES_TEX, .u.view=attachment};
        nvn_gpu_layout_ent layout = {.cls=NVN_GPU_RES_TEX};
        bind_fixture(c, &layout, &sample, 1);
        if (k == 0) { c->pass_desc.ncolor = 8; c->pass_desc.color[7].view = attachment; }
        if (k == 1) c->pass_desc.depth.view = attachment;
        if (k == 2) c->pass_desc.stencil.view = attachment;
        const int accepted = feedback_prepare(c, 0);
        const uint16_t mask = k == 0 ? 1u << 7 : NVK_FB_READ_DS;
        CHECK(slots[k], accepted && probe.overlap && probe.add == 1 && probe.writes == 1 &&
                        probe.restart == 1 && probe.restart_mask == mask);
    }

    reinit(c, p);
    // 1 和 4182 的两位相同，图像身份不同。假阳性必须抵达精确比较，且不产生快照。
    struct nvn_gpu_tex_s collision_tex = {.image=(VkImage)(uintptr_t)4182, .aspect=VK_IMAGE_ASPECT_COLOR_BIT};
    struct nvn_gpu_view_s collision = *view;
    collision.tex = &collision_tex;
    const nvn_gpu_binding sample = {.cls=NVN_GPU_RES_TEX, .u.view=&collision};
    nvn_gpu_layout_ent layout = {.cls=NVN_GPU_RES_TEX};
    bind_fixture(c, &layout, &sample, 1);
    c->pass_desc.ncolor = 1;
    c->pass_desc.color[0].view = view;
    CHECK("two-bit collision reaches exact comparison without a snapshot",
          feedback_prepare(c, 0) == 1 && probe.add == 1 && probe.overlap &&
          !c->feedback && !c->feedback_sets && !probe.restart);

    reinit(c, p);
    struct nvn_gpu_view_s mip = *view;
    mip.base_level = 1;
    const nvn_gpu_binding image = {.cls=NVN_GPU_RES_IMAGE, .u.view=&mip};
    layout.cls = NVN_GPU_RES_IMAGE;
    bind_fixture(c, &layout, &image, 1);
    c->pass_desc.ncolor = 1;
    c->pass_desc.color[0].view = view;
    CHECK("same image at another mip stays accepted",
          feedback_prepare(c, 0) == 1 && probe.overlap && !c->feedback &&
          !nvn_unimpl_count("draw", "graphics_image_feedback_overlap"));
}

static void whole_pool(struct nvn_gpu_cmd_s *c, struct nvn_gpu_pipe_s *p, nvn_gpu_view depth, nvn_gpu_view miss) {
    nvn_gpu_layout_ent layout = {.cls=NVN_GPU_RES_TEX};
    struct nvn_gpu_view_s stencil = *depth;
    stencil.aspect = VK_IMAGE_ASPECT_STENCIL_BIT;
    void *objects[] = {NULL, miss, depth};
    void *uviews[] = {depth};
    uint64_t keys[4] = {0};
    uint32_t heads[4] = {0}, next[] = {UINT32_MAX};
    const uint64_t img = (uint64_t)(uintptr_t)depth->tex->image;
    keys[pool_hash64(img, 4)] = img;
    struct nvn_gpu_pool_table_s pool = {
        .kind=NVN_GPU_POOL_IMAGE, .count=2, .objects=objects,
        .idx_cap=4, .ihead=heads, .unext=next, .uviews=uviews,
    };
    for (unsigned indexed = 0; indexed < 2; indexed++) {
        reinit(c, p);
        p->stage_ents[NVN_GPU_SH_FS] = &layout;
        p->stage_nent[NVN_GPU_SH_FS] = 1;
        c->pass_desc.depth.view = depth;
        c->pass_desc.stencil.view = &stencil; // 两个附件共用一个物理图像
        c->pool_active = 1;
        c->pool_binds[NVN_GPU_SH_FS][0] = &pool;
        pool.ikey = indexed ? keys : NULL;
        CHECK(indexed ? "indexed pool looks up shared image once" : "indexless pool skips empty and unrelated views",
              feedback_prepare(c, 0) == 1 && probe.add == 1 && probe.writes == 1 &&
              probe.restart == 1 && probe.restart_mask == NVK_FB_READ_DS);
    }
}

static void depth_write(struct nvn_gpu_cmd_s *c, struct nvn_gpu_pipe_s *p, nvn_gpu_view view) {
    reinit(c, p);
    c->pass_desc.depth.view = view;
    c->feedback_read_mask = NVK_FB_READ_DS;
    p->key.dfmt = NVN_FORMAT_DEPTH32F;
    p->key.ds.dt = p->key.ds.dw = 1;
    CHECK("unsampled depth write exits read-only pass",
          feedback_prepare(c, 0) == 1 && probe.writes == 1 && !probe.add &&
          probe.restart == 1 && probe.restart_mask == 0);
    memset(&probe, 0, sizeof probe);
    p->key.ds.dw = 0;
    CHECK("unsampled read-only depth keeps current pass",
          feedback_prepare(c, 0) == 1 && probe.writes == 1 && !probe.restart);
}

static void reject(struct nvn_gpu_cmd_s *c, struct nvn_gpu_pipe_s *p, nvn_gpu_view v, nvn_gpu_view image, int oom) {
    reinit(c, p);
    nvn_gpu_layout_ent layout[] = {{.cls=NVN_GPU_RES_TEX_SAMP}, {.cls=NVN_GPU_RES_IMAGE}};
    const nvn_gpu_binding binds[] = {
        {.ent=0, .cls=NVN_GPU_RES_TEX_SAMP, .u.ts.view=v},
        {.ent=1, .cls=NVN_GPU_RES_IMAGE, .u.view=image},
    };
    bind_fixture(c, layout, binds, 2);
    c->pass_desc.ncolor = 2;
    c->pass_desc.color[0].view = v;
    c->pass_desc.color[1].view = image;
    c->feedback_read_mask = NVK_FB_READ_DS;
    p->key.cfmt[0] = NVN_FORMAT_RGBA8;
    p->key.chmask.mask = 15;
    struct feedback_copy older = {0};
    c->feedback = &older;
    probe.fail_alloc = oom;
    uint32_t free_before;
    uint64_t reuse_before;
    nvn_gpu_vk_test_fb_stats(NULL, &reuse_before, &free_before);
    const int accepted = feedback_prepare(c, 0);
    uint32_t free_after;
    uint64_t reuse_after;
    nvn_gpu_vk_test_fb_stats(NULL, &reuse_after, &free_after);
    CHECK("late IMAGE fully rolls back tentative snapshot",
          !accepted && c->feedback == &older && c->feedback_stop == &older && !c->feedback_sets &&
          c->feedback_read_mask == NVK_FB_READ_DS && !probe.restart && free_before == free_after);
    CHECK("late IMAGE skip is non-sticky even when tentative allocation fails",
          rc_is(c->sticky, NVN_GPU_OK) && nvn_unimpl_count("draw", "graphics_image_feedback_overlap") == 1);
    if (!oom)
        CHECK("late IMAGE test actually borrowed and returned a node", reuse_after == reuse_before + 1);
    else {
        c->nbinds[NVN_GPU_SH_FS] = 1;
        CHECK("snapshot allocation failure without IMAGE keeps original sticky",
              !feedback_prepare(c, 0) && rc_is(c->sticky, NVN_GPU_E_OOM));
    }
}
int main(void) {
    struct nvn_gpu_cmd_s c;
    struct nvn_gpu_pipe_s p;
    struct nvn_gpu_tex_s tex[] = {
        {.image=(VkImage)(uintptr_t)1, .aspect=VK_IMAGE_ASPECT_COLOR_BIT},
        {.image=(VkImage)(uintptr_t)2, .aspect=VK_IMAGE_ASPECT_COLOR_BIT},
        {.image=(VkImage)(uintptr_t)3, .aspect=VK_IMAGE_ASPECT_DEPTH_BIT},
        {.image=(VkImage)(uintptr_t)4, .aspect=VK_IMAGE_ASPECT_STENCIL_BIT},
    };
    struct nvn_gpu_view_s view[] = {
        {.tex=&tex[0], .aspect=VK_IMAGE_ASPECT_COLOR_BIT, .levels=1, .layers=1},
        {.tex=&tex[1], .aspect=VK_IMAGE_ASPECT_COLOR_BIT, .levels=1, .layers=1},
        {.tex=&tex[2], .aspect=VK_IMAGE_ASPECT_DEPTH_BIT, .levels=1, .layers=1},
        {.tex=&tex[3], .aspect=VK_IMAGE_ASPECT_STENCIL_BIT, .levels=1, .layers=1},
    };
    cheap_paths(&c, &p, &view[0]);
    bloom_slots(&c, &p, view);
    whole_pool(&c, &p, &view[2], &view[0]);
    depth_write(&c, &p, &view[2]);
    nvn_gpu_vk_test_fb_free(nvn_gpu_vk_test_fb_alloc());
    reject(&c, &p, &view[0], &view[1], 0);
    reject(&c, &p, &view[0], &view[1], 1);
    nvn_gpu_vk_test_fb_drain();
    printf("feedback-prepare failures=%u\n", failures);
    return failures ? 1 : 0;
}
