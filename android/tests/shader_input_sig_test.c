// Build with the shader pool fixture's platform and backend stubs.
#include "../native/gfx_plat/nvk_shader.c"

void shader_input_sig_advance_registry(void);
static unsigned checks, failures;
static void expect(int ok, const char *name) {
    checks++;
    if (!ok) { failures++; fprintf(stderr, "FAIL: shader input signature: %s\n", name); }
}

static void check_ssbo(void) {
    struct rp_shader_req q = {0};
    struct s2a_direct_compile_context pc = {0};
    const uint32_t alignments[] = {0, 1, 2, 16, 256, 0x80000000u, 3, 24, 0xffffffffu};
    g_sbu_on = 0;
    memset(rp_S.ssbo, 0, sizeof rp_S.ssbo);
    for (size_t i = 0; i < sizeof alignments / sizeof *alignments; i++) {
        const uint32_t al = pc.storage_buffer_offset_alignment = alignments[i];
        for (unsigned shape = 0; shape < 6; shape++) {
            rp_S.ssbo[0][0].addr = shape == 0 ? 0 : (shape & 1 ? al : 0x100000000ull);
            rp_S.ssbo[2][15].addr = shape < 2 ? 0 : (shape & 2 ? (uint64_t)al * 4 : (uint64_t)al * 4 + 1);
            rp_S.ssbo[4][13].addr = shape < 4 ? 0 : UINT64_MAX;
            int want_any = 0, want_un = 0;
            for (int st = 0; st < 5; st++) for (int slot = 0; slot < 16; slot++) {
                uint64_t addr = rp_S.ssbo[st][slot].addr;
                want_any |= addr != 0;
                want_un |= al && addr % al != 0;
            }
            int any, un;
            const int unused = gfx_ssbo_align(&q, &pc, 3, 0, &any, &un);
            expect(any == want_any && un == want_un && !unused, "SSBO alignment matches modulo");
        }
    }

    memset(rp_S.ssbo, 0, sizeof rp_S.ssbo);
    pc.storage_buffer_offset_alignment = 16;
    if (!sbu_grow()) abort();
    g_sbu_on = 1;
    for (unsigned st = 0; st < 3; st++) {
        const uint8_t *key = stage_key(st);
        struct sbu_ent *e = sbu_slot(key, st, 0);
        memcpy(e->key, key, 8);
        e->nvn = (uint8_t)st;
        e->state = SBU_KNOWN;
        e->mask = st == 2 ? 1u << 15 : 1u << 3;
        g_sbu_n++;
    }
    int any, un;
    rp_S.ssbo[1][15].addr = 0x10001;
    expect(gfx_ssbo_align(&q, &pc, 3, 0, &any, &un) && any && !un, "unused slot 15 at a different stage");
    rp_S.ssbo[2][15].addr = 0x10000;
    expect(gfx_ssbo_align(&q, &pc, 3, 0, &any, &un) && any && !un, "used slot 15 aligned");
    rp_S.ssbo[2][15].addr++;
    expect(!gfx_ssbo_align(&q, &pc, 3, 0, &any, &un) && any && un, "used slot 15 unaligned");
    free(g_sbu); g_sbu = NULL; g_sbu_n = g_sbu_cap = 0; g_sbu_on = 0;
}

static void check_fact_caches(void) {
    static const uint64_t zero[8];
    rp_S.tex_base = 7; rp_S.tex_pool_n = 80;
    uint64_t before = g_sig_recomp;
    const uint64_t zero_sig = rp_tex_fact_sig(zero, 8, 7, 80);
    expect(graphics_high_fact_sig(0) == zero_sig && graphics_high_fact_sig(1) == zero_sig, "zero high slots match facts");
    expect(g_sig_recomp - before == 1, "zero high slots share one fact calculation");
    rp_S.tex[0][39] = 19;
    rp_S.img[0][7] = 27;
    uint64_t high[8] = {0};
    high[7] = 27;
    expect(graphics_high_fact_sig(0) == rp_tex_fact_sig(high, 8, 7, 80), "high image takes precedence at slot 7");
    before = g_sig_recomp;
    rp_S.tex[0][39] = 25;
    expect(graphics_high_fact_sig(0) == rp_tex_fact_sig(high, 8, 7, 80) && g_sig_recomp == before, "shadowed high tex stays cached");
    rp_S.img[0][7] = 0;
    high[7] = 25;
    expect(graphics_high_fact_sig(0) == rp_tex_fact_sig(high, 8, 7, 80) && g_sig_recomp == before + 1, "tex reappears after image clears");
    rp_S.tex[0][39] = 0;
    before = g_sig_recomp;
    expect(graphics_high_fact_sig(0) == zero_sig && g_sig_recomp == before, "return to zero shares cached facts");
    rp_S.tex_base = 0;
    expect(graphics_high_fact_sig(0) == rp_tex_fact_sig(zero, 8, 0, 80) && g_sig_recomp == before + 1, "zero cache checks pool base");
    rp_S.tex_pool_n = 9;
    expect(graphics_high_fact_sig(0) == rp_tex_fact_sig(zero, 8, 0, 9) && g_sig_recomp == before + 2, "zero cache checks pool size");
    shader_input_sig_advance_registry();
    expect(graphics_high_fact_sig(0) == rp_tex_fact_sig(zero, 8, 0, 9) && g_sig_recomp == before + 3, "zero cache checks registry generation");
    rp_S.tex_base = 7;
    rp_S.tex_pool_n = 80;
    before = g_sig_recomp;
    for (int slot = 0; slot < 32; slot++) {
        uint64_t expected = rp_tex_fact_sig(rp_S.tex[0], 32, 7, 80);
        expect(combined_fact_sig(0) == expected, "combined cache agrees with full fact computation");
        rp_S.tex[0][slot] = UINT64_C(1) << 20;
        expected = rp_tex_fact_sig(rp_S.tex[0], 32, 7, 80);
        expect(combined_fact_sig(0) == expected, "combined cache sees low-ID zero nonzero handle");
        expect(combined_fact_sig(0) == expected, "combined cache repeated hit");
    }
    expect(g_sig_recomp - before == 33, "combined equality checks each of the 32 slots");
}

static uint64_t input_sig_reference(const struct rp_shader_req *q,
                                   const struct s2a_direct_compile_context *pc, uint32_t stages, int with_tex_facts) {
    uint64_t hash = 1469598103934665603ull;
#define ADD(value) (hash = (hash ^ (uint64_t)(value)) * 1099511628211ull)
    ADD(s2a_source_epoch()); ADD(stages); ADD(rp_S.chmask.mask); ADD(q->prim);
    ADD(adv_blend_fact(q)); ADD(q->rt_count);
    for (int i = 0; i < 8; i++) ADD(q->rt_format[i]);
    for (unsigned st = 0; st < RP_PROG_STAGES; st++) if (stages & (1u << st)) {
        uint64_t key;
        memcpy(&key, rp_S.skey[st], sizeof key);
        ADD(key);
    }
    float alpha = rp_S.color.alpha_func >= 1 && rp_S.color.alpha_func <= 7 ? rp_S.alpha_ref : 0.0f;
    uint32_t alpha_bits;
    memcpy(&alpha_bits, &alpha, sizeof alpha_bits);
    ADD(rp_S.color.alpha_func); ADD(alpha_bits);
    ADD(!!rp_S.ms.a2c); ADD(!!rp_S.ms.a2c_dither);
    int dual = 0;
    for (int i = 0; i < 8; i++) {
        unsigned factors[] = {rp_S.blend[i].src_rgb, rp_S.blend[i].dst_rgb, rp_S.blend[i].src_a, rp_S.blend[i].dst_a};
        for (int j = 0; j < 4; j++) dual |= factors[j] >= 0x10 && factors[j] <= 0x13;
    }
    ADD(dual); ADD(rp_depth_zero()); ADD(rp_origin_lower_left()); ADD(pc->shader_draw_parameters);
    int any = 0, un = 0;
    for (int st = 0; st < 5; st++) for (int slot = 0; slot < 16; slot++) {
        const uint64_t addr = rp_S.ssbo[st][slot].addr;
        any |= addr != 0;
        un |= pc->storage_buffer_offset_alignment && addr % pc->storage_buffer_offset_alignment;
    }
    ADD(any); ADD(un); ADD(pc->storage_buffer_offset_alignment); ADD(rp_S.nattr);
    for (int i = 0; i < 16; i++) ADD(i < rp_S.nattr ? rp_S.attr[i].fmt : 0);
    for (unsigned st = 0; st < RP_PROG_STAGES; st++) if (stages & (1u << st)) {
        uint32_t mask = 0;
        for (int i = 0; i < 16; i++) if (rp_S.ubo[st][i].size) mask |= 1u << i;
        ADD(mask);
    }
    ADD(rp_S.tex_pool_n); ADD(rp_S.samp_pool_n); ADD(rp_S.tf_on); ADD(rp_S.tex_base);
    if (with_tex_facts) {
        ADD(rp_tex_fact_sig(rp_S.tex[0], 32, rp_S.tex_base, rp_S.tex_pool_n));
        ADD(rp_tex_fact_sig(rp_S.tex[1], 32, rp_S.tex_base, rp_S.tex_pool_n));
        ADD(rp_tex_fact_sig(&rp_S.tex[0][128], 128, rp_S.tex_base, rp_S.tex_pool_n));
        ADD(rp_tex_fact_sig(&rp_S.tex[1][128], 128, rp_S.tex_base, rp_S.tex_pool_n));
        for (unsigned st = 2; st < RP_PROG_STAGES; st++) if (stages & (1u << st)) {
            ADD(rp_tex_fact_sig(rp_S.tex[st], 32, rp_S.tex_base, rp_S.tex_pool_n));
            ADD(rp_tex_fact_sig(&rp_S.tex[st][128], 128, rp_S.tex_base, rp_S.tex_pool_n));
        }
        for (unsigned st = 0; st < RP_PROG_STAGES; st++) if (stages & (1u << st)) {
            uint64_t high[8];
            for (int slot = 0; slot < 8; slot++) {
                const uint64_t img = rp_S.img[st][slot];
                high[slot] = img != 0 ? img : rp_S.tex[st][32 + slot];
            }
            ADD(rp_tex_fact_sig(high, 8, rp_S.tex_base, rp_S.tex_pool_n));
        }
    }
#undef ADD
    return hash;
}

static void check_input(void) {
    struct s2a_direct_compile_context pc = {0};
    struct rp_shader_req q = {0};
    rp_S.skey_ok = 31;
    uint64_t keys[RP_PROG_STAGES] = {0};
    for (unsigned st = 0; st < RP_PROG_STAGES; st++) {
        rp_S.bser[st] = st + 1;
        for (int k = 0; k < 8; k++) rp_S.skey[st][k] = (uint8_t)(17 * st + k + 1);
        memcpy(&keys[st], rp_S.skey[st], sizeof keys[st]);
        rp_S.ubo[st][st].size = 16;
    }
    const unsigned masks[] = {1, 3, 7, 27, 31};
    for (int n = -1; n <= 17; n++) for (int i = 0; i < 8; i++) {
        const unsigned stages = masks[(unsigned)(n + 1 + i) % (sizeof masks / sizeof *masks)];
        rp_S.nattr = n;
        for (int j = 0; j < 16; j++) rp_S.attr[j].fmt = 31 * j + n + 2;
        memset(q.rt_format, 0, sizeof q.rt_format);
        q.rt_format[i] = 130 + i; q.rt_count = i + 1;
        rp_S.chmask.mask = 15u << (i * 4);
        rp_S.color.alpha_func = i + 1; rp_S.alpha_ref = (float)i * 0.125f;
        rp_S.ms.a2c = i & 1; rp_S.ms.a2c_dither = i & 2; rp_S.tf_on = n & 1;
        memset(rp_S.blend, 0, sizeof rp_S.blend);
        rp_S.blend[i].src_rgb = i & 1 ? 0x10 : 0x14;
        rp_S.blend[i].dst_rgb = i & 2 ? 0x11 : 0x0f;
        rp_S.blend[i].src_a = i & 4 ? 0x12 : 0x50;
        rp_S.blend[i].dst_a = i == 0 ? 0x13 : 0x33;
        q.prim = i;
        pc.shader_draw_parameters = i & 1; pc.storage_buffer_offset_alignment = i * 4;
        const unsigned st = i % RP_PROG_STAGES;
        rp_S.tex[st][i] = (i & 1) ? (UINT64_C(1) << 20) : 0;
        rp_S.img[st][i] = (i & 2) ? (UINT64_C(1) << 20) : 0;
        rp_S.tex[st][128 + i] = (n & 1) ? (UINT64_C(1) << 20) : 0;
        rp_tex_sep_gen[st]++;
        for (int with_facts = 0; with_facts <= 1; with_facts++) {
            const uint64_t actual = input_sig(&q, &pc, stages, keys, with_facts);
            expect(actual == input_sig_reference(&q, &pc, stages, with_facts), "input digest exactly matches prior field order");
        }
    }
}

int shader_input_sig_test(void) {
    check_ssbo();
    check_fact_caches();
    check_input();
    printf("shader input signature: %u checks, %u failures\n", checks, failures);
    return failures != 0;
}
