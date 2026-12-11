// SPDX-License-Identifier: Apache-2.0
// Reuse the host compiler and renderer stubs while exercising the real resolves.
#define main nvk_shader_pool_main
#define nvn_plat_flag pool_test_plat_flag
#include "nvk_shader_pool_test.c"
#undef nvn_plat_flag
#undef main

unsigned test_last_bucket_bytes(void);
unsigned test_last_bucket_scans(void);
int test_last_aligned(void);
uint64_t test_last_bad_gen(void);
const struct rp_prog *test_last_find(uint64_t key, uint64_t session, uint64_t generation);
void test_last_put(uint64_t key, uint64_t session, uint64_t generation, uint64_t bad_gen, const struct rp_prog *prog);
void test_last_retire(const struct rp_prog *prog);
const struct rp_prog *test_last_failed(void);

static int check_resolve;
static struct rp_prog *retire_during_slow;

int nvn_plat_flag(const char *name, int dflt) {
    if (!strcmp(name, "nvk_resolve_check")) return check_resolve;
    return pool_test_plat_flag(name, dflt);
}

static const struct rp_prog *find_at(uint64_t key, uint64_t session, uint64_t generation) {
    return test_last_find(key, session, generation);
}

static void put_at(uint64_t key, uint64_t session, uint64_t generation, const struct rp_prog *prog) {
    test_last_put(key, session, generation, test_last_bad_gen(), prog);
}

static void checked_layout(void) {
    static struct rp_prog p;
    put_at(0, 1, 1, &p);
    CHECK(test_last_bucket_bytes() == 64 && test_last_aligned(), "one_aligned_cache_line");
    CHECK(find_at(0, 1, 1) == &p, "zero_key_is_valid");
    const unsigned before = test_last_bucket_scans();
    for (unsigned i = 0; i < 64; i++) CHECK(find_at(0, 1, 1) == &p, "repeat_zero_key");
    const unsigned scans = test_last_bucket_scans() - before;
    printf("同键连续 64 问：扫描桶 %u，桶宽 %u B\n", scans, test_last_bucket_bytes());
    CHECK(!scans, "mru_skips_bucket");
    nvk_shader_last_test_drop();
}

static void bucket_and_tags(void) {
    static struct rp_prog p[5];
    // 这些键只在位 12–14 不同，都进同一个桶。
    for (unsigned i = 0; i < 4; i++) put_at((uint64_t)i << 12, 1, 1, &p[i]);
    const unsigned before = test_last_bucket_scans();
    for (unsigned i = 0; i < 4; i++) CHECK(find_at((uint64_t)i << 12, 1, 1) == &p[i], "four_ways_hit %u", i);
    CHECK(test_last_bucket_scans() - before == 4, "each_nonhot_key_inspects_one_bucket");
    put_at(4ull << 12, 1, 1, &p[4]);
    CHECK(!find_at(0, 1, 1), "round_robin_evicts_first_way");
    for (unsigned i = 1; i <= 4; i++) CHECK(find_at((uint64_t)i << 12, 1, 1) == &p[i], "round_robin_preserves_other_ways %u", i);

    put_at(0, 1, 1, &p[0]);
    put_at(2, 1, 1, test_last_failed());
    CHECK(find_at(2, 1, 1) == test_last_failed(), "permanent_failure_is_cached");
    CHECK(!find_at(2, 2, 1) && !find_at(2, 2, 1), "session_clears_hot");
    CHECK(!find_at(0, 2, 1), "session_clears_buckets");
    put_at(2, 2, 1, test_last_failed());
    CHECK(find_at(2, 2, 1) == test_last_failed(), "failure_can_be_cached_in_new_session");
    CHECK(!find_at(2, 2, 2) && !find_at(2, 2, 2), "generation_clears_failure");
    put_at(0, 2, 2, &p[0]);
    CHECK(find_at(0, 2, 2) == &p[0], "generation_can_reuse_key");
    nvk_shader_last_test_drop();
}

static void retire_table(void) {
    static struct rp_prog invalid, other;
    put_at(41, 1, 1, &invalid);
    put_at(42, 1, 1, &other);
    CHECK(find_at(41, 1, 1) == &invalid, "retire_fixture_starts_warm");
    const uint64_t before = test_last_bad_gen();
    test_last_retire(&invalid);
    CHECK(test_last_bad_gen() == before + 1, "retire_advances_generation");
    CHECK(!find_at(41, 1, 1) && !find_at(41, 1, 1), "retirement_clears_hot_program");
    CHECK(!find_at(42, 1, 1), "retirement_clears_bucket_entries");
    put_at(41, 1, 1, &invalid);
    CHECK(!find_at(41, 1, 1), "retired_program_cannot_be_reinserted");
    nvk_shader_last_test_drop();
}

static void *retire_one(void *p) {
    test_last_retire(p);
    return NULL;
}

// 插在真实 miss 的代号采样与慢路之间，只让测试用的另一个程序在后台退役。
void test_last_before_slow(void) {
    if (!retire_during_slow) return;
    struct rp_prog *p = retire_during_slow;
    retire_during_slow = NULL;
    pthread_t worker;
    const int rc = pthread_create(&worker, NULL, retire_one, p);
    CHECK(!rc, "retire worker created");
    if (!rc) CHECK(!pthread_join(worker, NULL), "retire worker joined");
}

static void *retire_repeatedly(void *p) {
    for (int i = 0; i < 256; i++) test_last_retire(p);
    return NULL;
}

static void concurrent_put(void) {
    static struct rp_prog invalid;
    pthread_t worker;
    const int rc = pthread_create(&worker, NULL, retire_repeatedly, &invalid);
    CHECK(!rc, "concurrent retire worker created");
    if (rc) return;
    for (int i = 0; i < 256; i++) {
        put_at(3, 1, 1, &invalid);
        (void)find_at(3, 1, 1);
    }
    CHECK(!pthread_join(worker, NULL), "concurrent retire worker joined");
    CHECK(!find_at(3, 1, 1), "concurrent_retire_leaves_no_stale_entry");
    nvk_shader_last_test_drop();
}

static void actual_resolve(int compute) {
    static struct rp_prog in_flight[2];
    rp_shader_reset();
    s2a_source_clear();
    rp_state_reset();
    nvn_unimpl_reset();
    last_red[0] = 0;
    fake_reg_changes = 0;
    struct rp_shader_req q = {.prim = 4};
    const struct rp_prog *old = NULL, *p = NULL;
    if (compute) {
        source();
        fake_cs_success = 1;
    } else {
        uint8_t keys[3][8];
        for (unsigned st = 0; st < 3; st++) gs_source(st, 0, keys[st]);
        alias_bind(keys);
        fake_gs_success = 1;
    }
    bind_pools(100);
    retire_during_slow = &in_flight[compute];
    int rc = compute ? rp_shader_resolve_compute(&old) : rp_shader_resolve(&q, &old);
    CHECK(!rc && old, "initial_%s_resolves rc=%d red=%s", compute ? "compute" : "graphics", rc, last_red);
    CHECK(!nvk_shader_last_allocated(), "mid_slow_gen_discards_%s_put", compute ? "compute" : "graphics");
    if (!old) { retire_during_slow = NULL; return; }
    rc = compute ? rp_shader_resolve_compute(&p) : rp_shader_resolve(&q, &p);
    CHECK(!rc && p == old && nvk_shader_last_allocated(), "stable_%s_slow_result_is_cached", compute ? "compute" : "graphics");
    uint64_t hits = compute ? nvk_shader_cs_fast_hits() : nvk_shader_gfx_fast_hits();
    rc = compute ? rp_shader_resolve_compute(&p) : rp_shader_resolve(&q, &p);
    const uint64_t now = compute ? nvk_shader_cs_fast_hits() : nvk_shader_gfx_fast_hits();
    CHECK(!rc && p == old && now == hits + 1, "%s_warm_hit", compute ? "compute" : "graphics");
    test_last_retire(old);
    rc = compute ? rp_shader_resolve_compute(&p) : rp_shader_resolve(&q, &p);
    hits = compute ? nvk_shader_cs_fast_hits() : nvk_shader_gfx_fast_hits();
    CHECK(!rc && p && p != old && hits == now, "retired_%s_is_never_fast_returned rc=%d", compute ? "compute" : "graphics", rc);
    CHECK(nvn_unimpl_count("shader", "resolve_fast_path_mismatch") == 0 &&
          !strstr(last_red, "resolve_fast_path_mismatch"), "resolve_check_agrees");
    fake_gs_success = fake_cs_success = 0;
    rp_shader_reset();
    s2a_source_clear();
}

int main(int argc, char **argv) {
    check_resolve = argc == 2 && !strcmp(argv[1], "--check");
    checked_layout();
    if (argc != 2 || strcmp(argv[1], "--baseline")) {
        bucket_and_tags();
        retire_table();
        concurrent_put();
        actual_resolve(0);
        actual_resolve(1);
    }
    if (failures) printf("✗ nvk_shader_last_tab：%d 项不通\n", failures);
    else printf("✓ nvk_shader_last_tab：%d 项检查，0 项红\n", checks);
    return failures != 0;
}
