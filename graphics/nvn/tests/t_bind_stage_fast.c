// SPDX-License-Identifier: Apache-2.0
#define main replay_suite_main
#define nvn_plat_flag replay_suite_flag
#include <t_nvn_replay.c>
#undef nvn_plat_flag
#undef main
#include "runtime/include/s2a_t_result.h"

static int fast_on = 1;
int nvn_plat_flag(const char *name, int dflt) {
    if (!strcmp(name, "nvk_bind_fast")) return fast_on;
    return replay_suite_flag(name, dflt);
}

extern unsigned test_bind_builds;
int test_bind_stage(nvn_gpu_cmd c, const struct rp_prog *pg, int st, uint32_t base_instance,
                    int keep, int part, const nvn_gpu_view *tv, const nvn_gpu_samp *ts);
void test_bind_dims(uint32_t x, uint32_t y, uint32_t z);
int test_drv0_prefix(void);

static uint32_t arena_u32(uint64_t off, uint32_t field) {
    uint32_t v;
    memcpy(&v, g_arena + off + field, sizeof v);
    return v;
}

static void t_empty_stage(void) {
    fast_on = 0;   // 单独钉住空阶段分支，不走整组快退
    CHECK(test_bind_stage(&g_fake_cmd, &g_fprog, 0, 0, 0, 0, NULL, NULL));
    CHECK(g_bind_calls[0] == 1 && g_nfb[0] == 0);
    const unsigned before = test_bind_builds;
    CHECK(test_bind_stage(&g_fake_cmd, &g_fprog, 0, 0, 1, 0, NULL, NULL));
    const int empty_skipped_build = test_bind_builds == before && g_bind_calls[0] == 1;
    CHECK(empty_skipped_build);
}

static void t_drv0(void) {
    g_fprog.nent[0] = 1;
    g_fprog.ent[0][0] = (nvn_gpu_layout_ent){.cls = NVN_GPU_RES_UBO, .src_kind = NVN_RB_DRV0, .count = 1};
    rp_S.ssbo[0][0].addr = 0x11223000;
    CHECK(test_bind_stage(&g_fake_cmd, &g_fprog, 0, 3, 0, 0, NULL, NULL));
    const uint64_t orig = g_fb[0][0].u.b.off;
    CHECK(arena_u32(orig, 0x644) == 3 && arena_u32(orig, 0x110) == 0x11223000);
    const unsigned builds = test_bind_builds;
    CHECK(test_bind_stage(&g_fake_cmd, &g_fprog, 0, 3, 1, 0, NULL, NULL));
    const int keep_skipped_build = test_bind_builds == builds && g_bind_calls[0] == 1;
    CHECK(keep_skipped_build);
    CHECK(test_bind_stage(&g_fake_cmd, &g_fprog, 0, 3, 0, 0, NULL, NULL));
    CHECK(g_fb[0][0].u.b.off == orig);
    CHECK(test_bind_stage(&g_fake_cmd, &g_fprog, 0, 4, 1, 0, NULL, NULL));
    CHECK(g_fb[0][0].u.b.off != orig && arena_u32(g_fb[0][0].u.b.off, 0x644) == 4);
    const int gfx_prefix_matches = test_drv0_prefix();
    CHECK(gfx_prefix_matches);

    test_bind_dims(3, 5, 7);
    rp_S.ubo[NVN_GPU_SH_CS][0].addr = 0x10203000;
    CHECK(test_bind_stage(&g_fake_cmd, &g_fprog, NVN_GPU_SH_CS, 0, 0, 0, NULL, NULL));
    const uint64_t cs = g_cb[0].u.b.off;
    CHECK(arena_u32(cs, 0x200) == 3 && arena_u32(cs, 0x208) == 7 && arena_u32(cs, 0x210) == 0x10203000);
    CHECK(test_bind_stage(&g_fake_cmd, &g_fprog, NVN_GPU_SH_CS, 0, 0, 0, NULL, NULL));
    CHECK(g_cb[0].u.b.off == cs);
    test_bind_dims(3, 5, 8);
    CHECK(test_bind_stage(&g_fake_cmd, &g_fprog, NVN_GPU_SH_CS, 0, 0, 0, NULL, NULL));
    const uint64_t changed = g_cb[0].u.b.off;
    const int dims_miss = changed != cs && arena_u32(changed, 0x208) == 8;
    CHECK(dims_miss);
    rp_S.ubo[NVN_GPU_SH_CS][0].addr = 0x10204000;
    CHECK(test_bind_stage(&g_fake_cmd, &g_fprog, NVN_GPU_SH_CS, 0, 0, 0, NULL, NULL));
    CHECK(g_cb[0].u.b.off != changed && arena_u32(g_cb[0].u.b.off, 0x210) == 0x10204000);
}

static void t_drv2(void) {
    g_fprog.ent[0][0].src_kind = NVN_RB_DRV2;
    rp_S.tex[0][0] = 0xab;
    rp_S.tex[0][32] = 0x0c;
    rp_S.img[0][0] = 0x5fe;
    rp_S.tex[0][128] = 0x2b;
    rp_S.samp[0][0] = 0x0300000;
    CHECK(test_bind_stage(&g_fake_cmd, &g_fprog, 0, 0, 0, 0, NULL, NULL));
    const uint64_t off = g_fb[0][0].u.b.off;
    const int drv2_image_overlap = arena_u32(off, 0x120) == 0x5fe;
    CHECK(drv2_image_overlap);
    CHECK(arena_u32(off, 0x20) == 0xab && arena_u32(off, 0x168) == 0x2b && arena_u32(off, 0x568) == 0x0300000);
    CHECK(test_bind_stage(&g_fake_cmd, &g_fprog, 0, 0, 0, 0, NULL, NULL));
    CHECK(g_fb[0][0].u.b.off == off);
    rp_S.img[0][0] = 0;
    CHECK(test_bind_stage(&g_fake_cmd, &g_fprog, 0, 0, 0, 0, NULL, NULL));
    CHECK(g_fb[0][0].u.b.off != off && arena_u32(g_fb[0][0].u.b.off, 0x120) == 0x0c);
}

static void t_part(int mode) {
    static struct rp_prog pg;
    pg.nent[0] = 2;
    pg.ent[0][0] = (nvn_gpu_layout_ent){.cls = NVN_GPU_RES_UBO, .src_kind = NVN_RB_DRV0, .count = 1};
    pg.ent[0][1] = (nvn_gpu_layout_ent){.cls = NVN_GPU_RES_TEX_SAMP, .src_kind = NVN_RB_TEX, .count = 1};
    struct nvn_gpu_view_s view = {0};
    struct nvn_gpu_samp_s samp = {0};
    nvn_gpu_view tv[2] = {NULL, &view};
    nvn_gpu_samp ts[2] = {NULL, &samp};
    CHECK(test_bind_stage(&g_fake_cmd, &pg, 0, 0, 0, 0, tv, ts));
    uint64_t before[4], after[4];
    rp_bind_part_stats(before);
    CHECK(test_bind_stage(&g_fake_cmd, &pg, 0, 0, 0, 1, tv, ts));
    rp_bind_part_stats(after);
    CHECK(after[0] - before[0] == (unsigned)(mode == 1) && after[1] - before[1] == (unsigned)(mode != 0));
    CHECK(after[2] - before[2] == (unsigned)(mode == 2) && after[3] == before[3]);

    memcpy(before, after, sizeof before);
    if (mode == 2) rp_S.ssbo[0][0].addr ^= 0x1000;  // 故意让诊断对照看到变了的驱动数据
    tv[1] = NULL;
    const int calls = g_bind_calls[0];
    CHECK(!test_bind_stage(&g_fake_cmd, &pg, 0, 0, 0, 1, tv, ts));
    CHECK(g_bind_calls[0] == calls && nvn_unimpl_count("draw", "texture_slot_unresolved") == 1);
    rp_bind_part_stats(after);
    const int partial_skip_flushed = after[0] - before[0] == (unsigned)(mode == 1) && after[1] == before[1] &&
          after[2] - before[2] == (unsigned)(mode == 2) && after[3] - before[3] == (unsigned)(mode == 2);
    CHECK(partial_skip_flushed);
}

int main(int argc, char **argv) {
    const int empty = argc == 2 && !strcmp(argv[1], "--empty");
    if (empty) t_empty_stage();
    else {
        const char *part = getenv("T_BIND_PART");
        t_drv0();
        t_drv2();
        t_part(part ? atoi(part) : 0);
    }
    printf("bind_stage_fast: %d checks, %d failures\n", g_checks, g_fail);
    return S2A_T_RESULT("t_bind_stage_fast", g_fail);
}
