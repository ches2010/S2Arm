#define main replay_main
#define nvn_plat_flag replay_plat_flag
#include "t_nvn_replay.c"
#undef nvn_plat_flag
#undef main
#include <sched.h>

enum { BATCHES = 512, WORKERS = 4, WORKER_BATCHES = 128 };
static _Atomic int timing_flag, start_workers;
static _Atomic unsigned ready_workers;

int nvn_plat_flag(const char *name, int dflt) {
    if (!strcmp(name, "nvk_res_tm") && dflt == 0)
        return atomic_load_explicit(&timing_flag, memory_order_relaxed);
    return replay_plat_flag(name, dflt);
}

// Called only from the test build of rp_buf.c.
#ifdef T_BUF_RES_CLOCK_PROBE
static _Atomic unsigned clock_calls;
void test_buf_res_clock(void) {
    atomic_fetch_add_explicit(&clock_calls, 1, memory_order_relaxed);
}
#endif

static unsigned resolve_batches(unsigned count) {
    unsigned failed = 0;
    const uint64_t addr = (uintptr_t)g_block_mem, size = PG;
    for (unsigned i = 0; i < count; i++) {
        nvn_gpu_buf buf = NULL;
        uint64_t off = UINT64_MAX;
        unsigned char ok = 0;
        if (!rp_buf_resolve_multi(1, &addr, &size, &buf, &off, &ok) || !ok || !buf || off)
            failed++;
    }
    return failed;
}

static void *worker(void *param) {
    atomic_fetch_add_explicit(&ready_workers, 1, memory_order_release);
    while (!atomic_load_explicit(&start_workers, memory_order_acquire)) sched_yield();
    unsigned *failed = param;
    *failed = resolve_batches(WORKER_BATCHES);
    return NULL;
}

static int sample(const char *name, unsigned workers, int expected_on, const char *failure) {
    uint64_t perf[RP_PERF_N];
    unsigned failed[WORKERS] = {0};
    rp_perf_take(perf);
#ifdef T_BUF_RES_CLOCK_PROBE
    atomic_store(&clock_calls, 0);
#endif
    if (workers == 1) {
        failed[0] = resolve_batches(BATCHES);
    } else {
        pthread_t threads[WORKERS];
        for (unsigned i = 0; i < workers; i++)
            if (pthread_create(&threads[i], NULL, worker, &failed[i])) abort();
        while (atomic_load_explicit(&ready_workers, memory_order_acquire) != workers) sched_yield();
        atomic_store_explicit(&start_workers, 1, memory_order_release);
        for (unsigned i = 0; i < workers; i++)
            if (pthread_join(threads[i], NULL)) abort();
    }
    rp_perf_take(perf);
    const uint64_t wait = perf[RP_PERF_RES_LW_NS];
    const unsigned batches = workers == 1 ? BATCHES : workers * WORKER_BATCHES;
    printf("%s batches=%u MP_LOG=%llu", name, batches, (unsigned long long)perf[RP_PERF_BUF_LOG_WORDS]);
    int wrong = (wait > 0) != expected_on;
#ifdef T_BUF_RES_CLOCK_PROBE
    const unsigned clocks = atomic_load(&clock_calls);
    printf(" clocks=%u", clocks);
    wrong |= clocks != (expected_on ? 2 * batches : 0);
#endif
    printf(" RP_PERF_RES_LW_NS=%llu\n", (unsigned long long)wait);
    for (unsigned i = 0; i < workers; i++) CHECK(failed[i] == 0);
    CHECK(perf[RP_PERF_RES_N] == batches && perf[RP_PERF_BUF_LOG_WORDS] == batches);
    CHECK(perf[RP_PERF_RES_FIND_NS] == 0 && perf[RP_PERF_RES_LA_NS] == 0);
    if (g_fail) return 1;
    if (wrong) {
        printf("RED %s\n", failure);
        return 1;
    }
    return 0;
}

int main(int argc, char **argv) {
    const int concurrent = argc == 2 && !strcmp(argv[1], "concurrent");
    g_buf_cpu_auto = g_pg_tracked = 1;
    g_flag_buf_dirtylog = g_log_fake_on = 1;
    g_log_ident++;
    g_block_mem = (uint8_t *)(((uintptr_t)g_block_arena + BLOCK_TEST_ALIGN - 1) &
                             ~(uintptr_t)(BLOCK_TEST_ALIGN - 1));
    nvn_be_pool_add(g_block_mem, BLOCK_TEST_PAGES * PG);
    nvn_be_sub_begin();

    int failed;
    if (concurrent) {
        // Initialize the unrelated rp_exec cache on the main thread. Keep the workload
        // below its 4096-call refresh while exercising the cold buffer timing cache.
        CHECK(!rp_hot_own());
        atomic_store(&timing_flag, 1);
        failed = sample("cold-on concurrent", WORKERS, 1, "enabled-timing");
    } else {
        unsigned ignored = 0;
        failed = sample("cold-off", 1, 0, "disabled-timing");
        if (!failed) {
            atomic_store(&timing_flag, 1);
            ignored += resolve_batches(BATCHES); // Cross the live sampling interval.
            failed = sample("live-on", 1, 1, "refresh-on");
        }
        if (!failed) {
            atomic_store(&timing_flag, 0);
            ignored += resolve_batches(BATCHES);
            failed = sample("live-off", 1, 0, "refresh-off");
        }
        CHECK(ignored == 0);
    }
    nvn_be_sub_commit();
    fake_complete(NVN_GPU_DONE_OK);
    nvn_be_pool_del(g_block_mem);
    nvn_be_shutdown_session();
    if (failed || g_fail) return 1;
    printf("✓ t_buf_res_tm：%d 项检查 0 红\n", g_checks);
    return 0;
}
