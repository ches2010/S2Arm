// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
#define main replay_test_main
#include <t_nvn_replay.c>
#undef main

void rp_test_pool_last_counts(unsigned *hits, unsigned *fallback);
static void t_pool_last_memo(void) {
    const uint64_t base = (uint64_t)(uintptr_t)g_pn_arena, big = sizeof g_pn_arena;
    const uint64_t small_off = 0x10000, small = 0x2000;
    const uint8_t *mem = NULL;
    uint64_t bytes = 0;
    unsigned hits0, hits1, fallback0, fallback1;
    pm_flag(1);
    nvn_be_pool_add(g_pn_arena, big);
    CHECK(rp_pool_find(base + 32, 8, &mem, &bytes) && mem == g_pn_arena && bytes == big);
    rp_test_pool_last_counts(&hits0, &fallback0);
    for (unsigned page = 1; page <= 64; page++) {
        const uint64_t addr = base + 4096 * page + 32;
        CHECK(rp_pool_find(addr, 8, &mem, &bytes) && mem == g_pn_arena && bytes == big);
    }
    rp_test_pool_last_counts(&hits1, &fallback1);
    printf("同池跨页 64 问：最近命中 %u，后级查找 %u\n", hits1 - hits0, fallback1 - fallback0);
    const int cross_page_last = hits1 - hits0 == 64 && fallback1 == fallback0;
    CHECK(cross_page_last);

    // 覆盖回落后仍悬空的最近命中，登记表推进代际便不能再答。
    nvn_be_pool_del(g_pn_arena);
    const int removed_epoch_misses = !rp_pool_find(base + 32, 8, &mem, &bytes);
    CHECK(removed_epoch_misses);
    nvn_be_pool_add(g_pn_arena, big);
    nvn_be_pool_add(g_pn_arena + small_off, small);
    CHECK(rp_pool_find(base + 32, 8, &mem, &bytes) && mem == g_pn_arena && bytes == big);
    const int nested_upper_bound = rp_pool_find(base + small_off + 32, 8, &mem, &bytes) &&
        mem == g_pn_arena + small_off && bytes == small;
    CHECK(nested_upper_bound);
    CHECK(rp_pool_find(base + small_off + small + 32, 8, &mem, &bytes) && mem == g_pn_arena && bytes == big);
    const int nested_lower_bound = rp_pool_find(base + small_off + 32, 8, &mem, &bytes) &&
        mem == g_pn_arena + small_off && bytes == small;
    CHECK(nested_lower_bound);
    const int inner_too_short = rp_pool_find(base + small_off + small - 8, 16, &mem, &bytes) &&
        mem == g_pn_arena && bytes == big;
    CHECK(inner_too_short);
    nvn_be_pool_del(g_pn_arena + small_off);
    nvn_be_pool_del(g_pn_arena);
}

int main(void) {
    t_pool_last_memo();
    if (g_fail) printf("✗ t_pool_last_memo：%d 项不通\n", g_fail);
    else printf("✓ t_pool_last_memo：%d 项检查，0 项红\n", g_checks);
    return g_fail != 0;
}
