// 贴图登记表的无锁读（rp_res.c rp_tex_snap_by_id，开关 nvk_treg_lockfree）：
//   ① 单线程：开 / 关两档对同一串登记 / 注销 / 扩容读到的快照逐字节相同；
//   ② 两线程：写线程不停登记（快照每个字都由同一个数推出）、注销、扩容，读线程开着无锁读不停读，读到的快照必须自洽（不撕裂），
//      且没登记的号读不到；用例本身在 TSan / ASan 下各跑一遍（tests/treg_lockfree_test.sh）。
//   ③ 确定性插入（编译带 S2A_TEST_TREG_MIDREAD）：无锁读拷到一半时同线程插一次「同号重登记」/「扩容换表」，读方必须退回持锁、读到期望的那份；
//      负对照（读方不核序号 / 写方不推序号 / 扩容立刻放旧表）靠这一组一次必红，不靠 ② 两线程碰时机。
// 编译与链接同 t_nvn_replay（重命名它的 main 与开关替身后 include）。
#define main replay_main
#define nvn_plat_flag base_plat_flag
#include "t_nvn_replay.c"
#undef main
#undef nvn_plat_flag
#include <pthread.h>
#include <stdatomic.h>
static int g_lf;
int nvn_plat_flag(const char *n, int d) { return !strcmp(n, "nvk_treg_lockfree") ? g_lf : base_plat_flag(n, d); }
extern uint64_t s2a_treg_lf_hits, s2a_treg_lf_retries;

static void fill(tex_t *t, view_t *v, uint32_t k) {   // 快照每个字都由 k 推出：读到的任何两个字不一致 = 撕裂
    uint32_t *w = (uint32_t *)(void *)t; for (size_t i = 0; i < sizeof *t / 4; i++) w[i] = k * 2654435761u + (uint32_t)i;
    uint32_t *x = (uint32_t *)(void *)v; for (size_t i = 0; i < sizeof *v / 4; i++) x[i] = k * 40503u + (uint32_t)i;
}
static int check(const tex_t *t, const view_t *v) {   // 1 = 自洽
    const uint32_t *w = (const uint32_t *)(const void *)t;   // 每块内相邻字之差为 1
    for (size_t i = 1; i < sizeof *t / 4; i++) if (w[i] - w[i - 1] != 1) return 0;
    const uint32_t *x = (const uint32_t *)(const void *)v;
    for (size_t i = 1; i < sizeof *v / 4; i++) if (x[i] - x[i - 1] != 1) return 0;
    // 两块属于同一次登记：由 t 第 0 字解出 k（2654435761 在 2^32 下可逆）再核 v 第 0 字
    const uint32_t inv = 244002641u;   // 2654435761 的模 2^32 逆元
    const uint32_t kk = w[0] * inv;
    return x[0] == kk * 40503u;
}
// 从测试登记项独立建立期望；重复访问同一编号的槽必须都属于同一份登记。
static uint64_t fact_mix(uint64_t h, const tex_t *t, const view_t *v, int in_pool) {
    const uint64_t values[4] = {t ? 1u : 2u,
        t ? (uint64_t)(v && v->set_format ? v->format : t->d.format) : (uint64_t)in_pool,
        t ? (uint64_t)(v && v->set_target ? v->target : t->d.target) : 0u,
        t ? (uint64_t)t->d.depth : 0u};
    for (unsigned j = 0; j < (t ? 4u : 2u); j++) h = (h ^ values[j]) * UINT64_C(1099511628211);
    return h;
}
static uint64_t fact_expected(const tex_t *t, const view_t *v, unsigned slots) {
    uint64_t h = UINT64_C(1469598103934665603);
    for (unsigned slot = 0; slot < slots; slot++) h = fact_mix(h, t, v, 1);
    return h;
}
static uint64_t fact_from_snaps(const uint64_t *handles, int n, int base, int count) {
    uint64_t h = UINT64_C(1469598103934665603);
    for (int i = 0; i < n; i++) {
        const int id = handles[i] ? (int)(handles[i] & 0xFFFFF) : base;
        tex_t t;
        view_t v;
        int has_v = 0;
        const int ok = rp_tex_snap_by_id(id, &t, &v, &has_v);
        h = fact_mix(h, ok ? &t : NULL, has_v ? &v : NULL, id >= base && id - base < count);
    }
    return h;
}
enum { FACT_ID = 32, FACT_SLOTS = 4 };
static tex_t g_fact_tex[2];
static view_t g_fact_view;
static uint64_t g_fact_want[3];
static atomic_long g_fact_bad;
static atomic_int g_stop, g_maxid = 3000; static atomic_long g_reads, g_torn, g_ghost;
enum { NID = 16 };   // 读写都挤在少数几个号上：撕裂只在写到一半时读到才看得见，号少才撞得上
static atomic_int g_live[NID];   // 写线程最后一次对这个号的动作：1 = 登记着
static void *writer(void *u) {
    (void)u; uint32_t s = 12345, k = 1;
    while (!atomic_load(&g_stop)) {
        s ^= s << 13; s ^= s >> 17; s ^= s << 5;
        const int id = (int)(s % NID);
        const unsigned fact = (s >> 8) % 3;
        if (fact == 2) nvn_be_unreg_tex_range(FACT_ID, 2);
        else nvn_be_reg_tex(FACT_ID, &g_fact_tex[fact], fact == 1 ? &g_fact_view : NULL);
        if ((s & 0x3ff) == 0 && atomic_load(&g_maxid) < 80000) {   // 一路扩容：登记越来越大的号，表要换好几次地址
            const int gid = atomic_fetch_add(&g_maxid, 1100) + 1100; tex_t t; view_t v; fill(&t, &v, k++); nvn_be_reg_tex(gid, &t, &v); continue; }
        if (s & 0x100000) { tex_t t; view_t v; fill(&t, &v, k++); atomic_store(&g_live[id], 1); nvn_be_reg_tex(id, &t, &v); }
        else { nvn_be_unreg_tex_range(id, 1); atomic_store(&g_live[id], 0); }
    }
    return NULL;
}
static void *reader(void *u) {
    (void)u; uint32_t s = 777;
    while (!atomic_load(&g_stop)) {
        s ^= s << 13; s ^= s >> 17; s ^= s << 5;
        int id = (s & 1) ? (int)(s % (NID + 200)) - 100 : (int)(s % (unsigned)(atomic_load(&g_maxid) + 2000));   // 也读负号、没扩到的号、一路扩出来的大号
        if (id == FACT_ID) id--;   // 摘要专用的登记项允许没有 view，单独按摘要真值检查。
        tex_t t; view_t v; int hv = 0;
        if (rp_tex_snap_by_id(id, &t, &v, &hv)) { if (!hv || !check(&t, &v)) atomic_fetch_add(&g_torn, 1); if (id < 0) atomic_fetch_add(&g_ghost, 1); }
        const uint64_t handles[FACT_SLOTS] = {FACT_ID, 0, FACT_ID | (UINT64_C(0x201) << 20), FACT_ID};
        const uint64_t fact = rp_tex_fact_sig(handles, FACT_SLOTS, FACT_ID, 1);
        if (fact != g_fact_want[0] && fact != g_fact_want[1] && fact != g_fact_want[2])
            atomic_fetch_add(&g_fact_bad, 1);
        atomic_fetch_add(&g_reads, 1);
    }
    return NULL;
}
#ifdef S2A_TEST_TREG_MIDREAD
// ③ 确定性插入（rp_res.c s2a_test_treg_midread）：无锁读拷到一半时，同一线程里插一次写方动作，读方必须认出序号变了、退回持锁重读，读到自洽的新 / 原快照
extern void (*s2a_test_treg_midread)(int);
static int g_mid_grow_id;   // 0 = 同号重登记换内容；> 0 = 登记这个大号（超出表长）逼扩容换表
static void midread(int id) {
    s2a_test_treg_midread = NULL;   // 只插一次
    tex_t t; view_t v;
    if (g_mid_grow_id) { fill(&t, &v, 777); nvn_be_reg_tex(g_mid_grow_id, &t, &v); }
    else { fill(&t, &v, 555); nvn_be_reg_tex(id, &t, &v); }
}
static int mid_case(const char *name, int grow_id, uint32_t want_k) {   // 0 = 通过
    pass_fresh(); g_lf = 1;
    tex_t t; view_t v; fill(&t, &v, 333); nvn_be_reg_tex(5, &t, &v);
    const uint64_t r0 = s2a_treg_lf_retries;
    g_mid_grow_id = grow_id; s2a_test_treg_midread = midread;
    int hv = 0; memset(&t, 0, sizeof t); memset(&v, 0, sizeof v);
    const int ok = rp_tex_snap_by_id(5, &t, &v, &hv);
    tex_t wt; view_t wv; fill(&wt, &wv, want_k);
    const int fired = s2a_test_treg_midread == NULL, retried = s2a_treg_lf_retries == r0 + 1;
    const int right = ok && hv && check(&t, &v) && !memcmp(&t, &wt, sizeof t) && !memcmp(&v, &wv, sizeof v);
    printf("插入（%s）：插入点%s、退回持锁 %s、读到%s\n", name, fired ? "触发" : "没触发", retried ? "1 次" : "0 次", right ? "自洽且是期望的那份" : "撕裂 / 不是期望的那份");
    s2a_test_treg_midread = NULL;
    return !(fired && retried && right);
}

static void midunreg(int id) {
    s2a_test_treg_midread = NULL;
    nvn_be_unreg_tex_range(id, 2);
}
static int mid_fact_case(const char *name, int grow_id, int unreg, uint32_t expected_k) {
    pass_fresh(); g_lf = 1;
    const uint64_t handles[] = {5, 0};
    tex_t t;
    view_t v;
    fill(&t, &v, 333);
    nvn_be_reg_tex(5, &t, &v);
    const uint64_t before = s2a_treg_lf_hits;
    const uint64_t original = rp_tex_fact_sig(handles, 2, 5, 2);
    const int fast = s2a_treg_lf_hits == before + 1 && original == fact_expected(&t, &v, 2);
    const uint64_t r0 = s2a_treg_lf_retries;
    g_mid_grow_id = grow_id;
    s2a_test_treg_midread = unreg ? midunreg : midread;
    const uint64_t actual = rp_tex_fact_sig(handles, 2, 5, 2);
    const int fired = s2a_test_treg_midread == NULL;
    const int retried = s2a_treg_lf_retries == r0 + 1;
    s2a_test_treg_midread = NULL;
    fill(&t, &v, expected_k);
    const uint64_t expected = unreg ? fact_expected(NULL, NULL, 2) : fact_expected(&t, &v, 2);
    const int right = actual == expected && rp_tex_fact_sig(handles, 2, 5, 2) == expected;
    printf("摘要插入（%s）：快路 %d，插入点 %d，锁内重读 %d，逐位相同 %d\n", name, fast, fired, retried, right);
    return !(fast && fired && retried && right);
}

extern void (*s2a_test_treg_table_midread)(void);
enum { FACT_GROW_ID = 5000 };
static int g_indexed_old_table;
static void mid_index(int id) {
    (void)id;
    g_indexed_old_table = 1;
}

static void mid_table(void) {
    s2a_test_treg_table_midread = NULL;
    tex_t t;
    view_t v;
    fill(&t, &v, 123);
    nvn_be_reg_tex(FACT_GROW_ID, &t, &v);
}
static int fact_table_pair(void) {
    pass_fresh();
    tex_t t;
    view_t v;
    fill(&t, &v, 123);
    nvn_be_reg_tex(5, &t, &v);   // 留一份小表，扩容后才有 FACT_GROW_ID。
    const uint64_t h = FACT_GROW_ID;
    const uint64_t r0 = s2a_treg_lf_retries;
    g_indexed_old_table = 0;
    s2a_test_treg_table_midread = mid_table;
    s2a_test_treg_midread = mid_index;
    const uint64_t actual = rp_tex_fact_sig(&h, 1, FACT_GROW_ID, 1);
    s2a_test_treg_midread = NULL;
    const int fired = s2a_test_treg_table_midread == NULL;
    const int retried = s2a_treg_lf_retries == r0 + 1;
    const int right = actual == fact_expected(&t, &v, 1);
    s2a_test_treg_table_midread = NULL;
    printf("换表指针与容量：插入点 %d，锁内重读 %d，逐位相同 %d，索引旧表 %d\n",
           fired, retried, right, g_indexed_old_table);
    pass_fresh();
    return !(fired && retried && right && !g_indexed_old_table);
}
#endif
int main(int argc, char **argv) {
#ifdef S2A_TEST_TREG_MIDREAD
    if (argc == 2 && !strcmp(argv[1], "--fact-table-pair-only")) return fact_table_pair();
#endif
    (void)argc; (void)argv;
    int fails = 0, fact_mismatches = 0;
    // ① 单线程两档对比
    for (int pass = 0; pass < 2; pass++) {
        pass_fresh(); g_lf = pass; uint32_t s = 99; uint64_t h = 1469598103934665603ull;
        for (int i = 0; i < 20000; i++) {
            s ^= s << 13; s ^= s >> 17; s ^= s << 5;
            const int id = (int)(s % 5000);
            if (s & 1) { tex_t t; view_t v; fill(&t, &v, s); nvn_be_reg_tex(id, &t, (s & 2) ? &v : NULL); } else nvn_be_unreg_tex_range(id, (int)(s >> 28));
            tex_t t; view_t v; int hv = 0; memset(&t, 0, sizeof t); memset(&v, 0, sizeof v);
            const int ok = rp_tex_snap_by_id((int)((s >> 8) % 5200) - 50, &t, &v, &hv);
            const uint64_t handles[] = {0, (s >> 4) % 5200, s, id};
            const int base = (int)((s >> 8) % 5200) - 50;
            const uint64_t fact = rp_tex_fact_sig(handles, 4, base, 2300);
            if (fact != fact_from_snaps(handles, 4, base, 2300)) fact_mismatches++;
            h = (h ^ fact) * UINT64_C(1099511628211);
            const uint8_t *b = (const uint8_t *)&t; h = (h ^ (uint64_t)ok) * 1099511628211ull;
            if (ok) { for (size_t q = 0; q < sizeof t; q++) h = (h ^ b[q]) * 1099511628211ull; b = (const uint8_t *)&v; for (size_t q = 0; q < sizeof v; q++) h = (h ^ b[q]) * 1099511628211ull; h = (h ^ (uint64_t)hv) * 1099511628211ull; }
        }
        static uint64_t h0; if (!pass) h0 = h; else if (h != h0) { printf("红：单线程开 / 关两档读到的不同\n"); fails++; }
        if (pass && !s2a_treg_lf_hits) { printf("红：开着却一次都没走无锁读\n"); fails++; }
    }
    printf("摘要逐位对照：40,000 组，差异 %d\n", fact_mismatches);
    if (fact_mismatches) fails++;
    // ② 两线程
    pass_fresh(); g_lf = 1; s2a_treg_lf_hits = s2a_treg_lf_retries = 0;
    fill(&g_fact_tex[0], &g_fact_view, 555);
    fill(&g_fact_tex[1], &g_fact_view, 777);
    g_fact_view.set_format = g_fact_view.set_target = 1;
    g_fact_want[0] = fact_expected(&g_fact_tex[0], NULL, FACT_SLOTS);
    g_fact_want[1] = fact_expected(&g_fact_tex[1], &g_fact_view, FACT_SLOTS);
    g_fact_want[2] = fact_expected(NULL, NULL, FACT_SLOTS);
    pthread_t w, r; pthread_create(&w, NULL, writer, NULL); pthread_create(&r, NULL, reader, NULL);
    struct timespec d = {1, 500000000}; nanosleep(&d, NULL); atomic_store(&g_stop, 1); pthread_join(w, NULL); pthread_join(r, NULL);
    printf("两线程：读 %ld 次，无锁读成 %llu、退回持锁 %llu；撕裂 %ld、读到越界号 %ld\n", atomic_load(&g_reads), (unsigned long long)s2a_treg_lf_hits,
           (unsigned long long)s2a_treg_lf_retries, atomic_load(&g_torn), atomic_load(&g_ghost));
    if (atomic_load(&g_torn) || atomic_load(&g_ghost)) fails++;
    printf("两线程摘要：%ld 次，混合登记 %ld\n", atomic_load(&g_reads), atomic_load(&g_fact_bad));
    if (atomic_load(&g_fact_bad)) fails++;
    if (s2a_treg_lf_hits < 1000) { printf("红：无锁读走得太少\n"); fails++; }
#ifdef S2A_TEST_TREG_MIDREAD
    fails += mid_case("同号重登记", 0, 555);       // 期望：重读到新登记的 555
    fails += mid_case("扩容换表", 5000, 333);      // 期望：号 5 没动，重读到 333；旧表不放（放了 ASan 当场报读已释放）
    fails += mid_fact_case("同号重登记", 0, 0, 555);
    fails += mid_fact_case("扩容换表", 5000, 0, 333);
    fails += mid_fact_case("注销范围", 0, 1, 0);
    fails += fact_table_pair();
#endif
    pass_fresh();
    printf("t_treg_lockfree：%d 红\n", fails);
    printf("%s t_treg_lockfree：%s\n", fails ? "✗" : "✓", fails ? "有不通" : "全过");
    return fails != 0;
}
