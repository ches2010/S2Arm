// Draw through the existing replay/backend fixture. Probe only the prepared slots.
#define main replay_main
#include "t_nvn_replay.c"
#undef main

unsigned test_draw_prep_uboa_count(void);
unsigned test_draw_prep_indirect_clears(void);
int test_draw_prep_overflow_slots(void);

static void require_prep(int ok, const char *case_name) {
    if (!ok) printf("RED %s\n", case_name);
    CHECK(ok);
}

static void prep_submit(stream *s) {
    q_draw(s); end(s); submit1(s); fake_complete(NVN_GPU_DONE_OK);
}

static void prep_expect_empty(void) {
    stream s = {0}; q_env(&s);
    const int before = g_gdraws;
    prep_submit(&s);
    require_prep(g_gdraws == before + 1 && test_draw_prep_uboa_count() == 0, "empty-preparation");
}

static void prep_push(stream *s, uint64_t target) {
    p_push_const *pc = put(s, OP_PUSH_CONST, sizeof *pc + 12);
    pc->compute = 0; pc->slot = 0; pc->offset = 0; pc->size = 12;
    const uint64_t addr = target - 0x1000;
    const uint32_t bytes = 32;
    memcpy(pc + 1, &addr, sizeof addr);
    memcpy((uint8_t *)(pc + 1) + sizeof addr, &bytes, sizeof bytes);
}

static void prep_indirect(void) {
    pass_fresh(); g_arena_used = 0; g_resolve_rc = 0;
    memset(g_pmem, 0, sizeof g_pmem);
    nvn_be_pool_add(g_pmem, sizeof g_pmem);
    const uint64_t base = (uintptr_t)g_pmem, ptr = base + PG + 64 - 0x1000;
    memcpy(g_pmem + 3 * PG + 8, &ptr, sizeof ptr);
    stream s = {0}; q_env(&s);
    g_fprog.nent[1] = 2;
    g_fprog.ent[1][0] = (nvn_gpu_layout_ent){.cls = NVN_GPU_RES_SSBO, .src_kind = NVN_RB_UBOA, .src_off = 8, .access = NVN_GPU_ACC_R, .count = 1};
    g_fprog.ent[1][1] = (nvn_gpu_layout_ent){.cls = NVN_GPU_RES_SSBO, .src_kind = NVN_RB_SBUFQ, .access = NVN_GPU_ACC_R, .count = 1};
    p_bind_buf *ub = put(&s, OP_BIND_UBO, sizeof *ub);
    *ub = (p_bind_buf){.stage = 1, .index = 0, .addr = base + 3 * PG, .size = 32};
    prep_push(&s, base + PG + 128);
    const int before = g_gdraws;
    prep_submit(&s);
    require_prep(g_gdraws == before + 1 && test_draw_prep_uboa_count() == 2 &&
                 g_nfb[1] == 2 && g_fb[1][0].u.b.off == PG + 64 &&
                 g_fb[1][1].u.b.off == PG + 128 && g_fb[1][1].u.b.len == 32, "prepare-uboa-sbufq");
    prep_expect_empty();
    const unsigned clears = test_draw_prep_indirect_clears();
    prep_expect_empty();
    const unsigned extra_clears = test_draw_prep_indirect_clears() - clears;
    printf("empty draw indirect state clears=%u (expect 0)\n", extra_clears);
    require_prep(extra_clears == 0, "empty-no-indirect-clear");
    nvn_be_pool_del(g_pmem);
    pass_fresh();
}

static void prep_overflow(void) {
    pass_fresh(); g_arena_used = 0; g_resolve_rc = 0; g_pg_tracked = 1;
    memset(g_pmem, 0, sizeof g_pmem);
    nvn_be_pool_add(g_pmem, sizeof g_pmem);
    const uint64_t base = (uintptr_t)g_pmem;
    uint64_t key = 0;
    CHECK(rp_buf_gpu_write_note(base + PG, 64, &key) != 0);
    stream s = {0}; q_env(&s);
    for (int i = 0; i < 65; i++) {
        g_fprog.ent[0][i] = (nvn_gpu_layout_ent){.cls = NVN_GPU_RES_SSBO, .src_kind = NVN_RB_SBUFP, .access = NVN_GPU_ACC_R, .count = 1};
        g_fprog.ent[1][i] = (nvn_gpu_layout_ent){.cls = NVN_GPU_RES_UBO, .src_kind = NVN_RB_CBUF, .access = NVN_GPU_ACC_R, .count = 1};
    }
    g_fprog.nent[0] = g_fprog.nent[1] = 65;
    p_bind_buf *sb = put(&s, OP_BIND_SSBO, sizeof *sb);
    *sb = (p_bind_buf){.stage = 0, .index = 0, .addr = base + 2 * PG, .size = 64};
    p_bind_buf *ub = put(&s, OP_BIND_UBO, sizeof *ub);
    *ub = (p_bind_buf){.stage = 1, .index = 0, .addr = base + PG, .size = 64};
    const int before = g_gdraws;
    prep_submit(&s);
    require_prep(g_gdraws == before + 1 && test_draw_prep_overflow_slots() == 3 &&
                 g_nfb[0] == 65 && g_nfb[1] == 65, "prepare-overflow-tail");
    nvn_be_pool_del(g_pmem);
    pass_fresh();
}

static void prep_rebind(void) {
    pass_fresh(); res_fresh(); g_arena_used = 0; g_resolve_rc = 0;
    g_gresolve_next = NULL; g_lib_reject_calls = 0;
    nvn_be_pool_add(g_pmem, sizeof g_pmem);
    const uint64_t base = (uintptr_t)g_pmem;
    tex_t sampled = mk_tex(673, 0, NVN_FORMAT_RGBA8, 16, 16, 4, 0); sampled.d.target = NVN_TEXTURE_TARGET_3D;
    tex_t img = mk_tex(674, 0x8000, NVN_FORMAT_RGBA8, 8, 8, 1, NVN_TEXTURE_FLAGS_IMAGE);
    samp_par samp = {0};
    nvn_be_reg_tex(7, &sampled, NULL); nvn_be_reg_tex(5, &img, NULL); nvn_be_reg_samp(3, &samp);
    nvn_be_set_tex_pool_n(8);
    stream s = {0}; q_env(&s);
    g_fprog.nent[1] = 1;
    g_fprog.ent[1][0] = (nvn_gpu_layout_ent){.cls = NVN_GPU_RES_TEX_SAMP, .src_kind = NVN_RB_TEX, .src_reg = 5,
                                           .src_reg2 = UINT16_MAX, .count = 1, .access = NVN_GPU_ACC_R};
    g_fprog.dtt[1][0] = NVN_TEXTURE_TARGET_2D + 1;
    g_fprog.lib_sourced = 1;
    g_gprog2 = g_fprog;
    g_gprog2.lib_sourced = 0;
    g_gprog2.dtt[1][0] = NVN_TEXTURE_TARGET_3D + 1;
    g_gprog2.nent[1] = 3;
    g_gprog2.ent[1][1] = (nvn_gpu_layout_ent){.cls = NVN_GPU_RES_SSBO, .src_kind = NVN_RB_SBUFQ, .access = NVN_GPU_ACC_R, .count = 1};
    g_gprog2.ent[1][2] = (nvn_gpu_layout_ent){.cls = NVN_GPU_RES_IMAGE, .src_kind = NVN_RB_IMG, .src_reg = 2,
                                           .count = 1, .access = NVN_GPU_ACC_RW};
    p_bind_handles *bh = put(&s, OP_BIND_TEX, sizeof *bh);
    bh->stage = 1; bh->first = 5; bh->n = 1; bh->h[0] = 7 | 3 << 20;
    rp_S.img[1][2] = 5;
    prep_push(&s, base + PG + 128);
    const int before = g_gdraws;
    prep_submit(&s);
    require_prep(g_lib_reject_calls == 1 && g_gdraws == before + 1 && g_nfb[1] == 3 &&
                 test_draw_prep_uboa_count() == 1 && g_fb[1][1].u.b.len == 32, "prepare-after-rebind");
    require_prep((rp_tex_debug_state(img.serial) & 4) != 0, "image-write-after-rebind");
    g_gresolve_next = NULL; g_lib_reject_calls = 0; rp_S.img[1][2] = 0;
    nvn_be_pool_del(g_pmem);
    pass_fresh();
}

int main(void) {
    prep_indirect();
    prep_overflow();
    prep_rebind();
    printf("%s t_draw_prep: %d checks, %d failures\n", g_fail ? "FAIL" : "✓", g_checks, g_fail);
    return g_fail != 0;
}
