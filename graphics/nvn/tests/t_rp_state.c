// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// 回放状态跨线程延续守卫：游戏可以用两个队列、两个线程交替提交（见 hle_nvn.c 的说明），
// 回放状态（rp_S 绑定 / 绘制计数 / 接收序号）必须跨提交、跨线程延续——这是「长期状态保持全局」的守门用例。
// 若哪天把 rp_S 之类的长期状态改成每线程一份，线程 B 接手续提交时看到的是零值，本用例红在 RED S1-carry。
// 负对照见 rp_state_thread_mutation_test.py（在 nvn_be_sub_begin 里清 rp_S = 模拟「状态不延续」）。
// 红行标记：RED S1-carry / S2-count。
#define main replay_other_tests_main
#include "t_nvn_replay.c"
#undef main
#include <pthread.h>

extern uint64_t rp_state_probe_tex;   // rp_draw.c：最近一笔绘制解析前读到的片元阶段槽 5 贴图字（S2A_RP_STATE_TEST）

static tex_t st_rt, st_tex;
static stream st_a, st_b;
static int st_gd0;

static void *thr_a(void *arg) {
    (void)arg;
    submit1(&st_a);
    return NULL;
}
static void *thr_b(void *arg) {
    (void)arg;
    submit1(&st_b);
    return NULL;
}

int main(void) {
    pass_fresh();
    st_rt = mk_tex(91001, 0, NVN_FORMAT_RGBA8, 64, 64, 1, 0);
    nvn_be_tex_init(&st_rt);
    st_tex = mk_tex(91002, 0, NVN_FORMAT_RGBA8, 32, 32, 1, 0);
    nvn_be_tex_init(&st_tex);
    samp_par sp;
    memset(&sp, 0, sizeof sp);
    sp.minf = NVN_MIN_FILTER_NEAREST;
    sp.magf = NVN_MAG_FILTER_NEAREST;
    sp.ws = NVN_WRAP_MODE_CLAMP;
    nvn_be_reg_tex(7, &st_tex, NULL);
    nvn_be_reg_samp(3, &sp);

    // 线程 A：设渲染目标 + 绑片元阶段槽 5（登记号 7）+ 画一笔
    q_env(&st_a);
    const tex_t *cs[1] = {&st_rt};
    put_set_rt_n(&st_a, cs, 1, NULL);
    g_fprog.nent[1] = 1;
    g_fprog.ent[1][0].cls = NVN_GPU_RES_TEX_SAMP;
    g_fprog.ent[1][0].src_kind = NVN_RB_TEX;
    g_fprog.ent[1][0].src_reg = 5;
    g_fprog.ent[1][0].src_reg2 = UINT16_MAX;
    g_fprog.dtt[1][0] = NVN_TEXTURE_TARGET_2D + 1;
    p_bind_handles *bh = put(&st_a, OP_BIND_TEX, sizeof *bh);
    bh->stage = 1;
    bh->first = 5;
    bh->n = 1;
    bh->h[0] = 7u | 3u << 20;
    q_draw(&st_a);
    end(&st_a);

    // 线程 B：不重设任何状态，只画一笔——必须沿用 A 留下的绑定
    q_env(&st_b);
    q_draw(&st_b);
    end(&st_b);

    t_tex1_fast();
    t_state_apply_bindings();
    st_gd0 = g_gdraws;
    pthread_t ta, tb;
    pthread_create(&ta, NULL, thr_a, NULL);
    pthread_join(ta, NULL);
    rp_state_probe_tex = 0;
    pthread_create(&tb, NULL, thr_b, NULL);
    pthread_join(tb, NULL);

    const unsigned seen = (unsigned)(rp_state_probe_tex & 0xFFFFF);
    CHECK(seen == 7);
    if (seen != 7) printf("RED S1-carry：换线程接手续提交时绑定没延续（槽 5 见 %u，期望 7）\n", seen);
    CHECK((long)g_gdraws == (long)st_gd0 + 2);
    if ((long)g_gdraws != (long)st_gd0 + 2) printf("RED S2-count：绘制计数没跨线程累计（%d → %lld，期望 +2）\n", st_gd0, (long long)g_gdraws);
    printf("t_rp_state：%d 项检查，%d 项红\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
