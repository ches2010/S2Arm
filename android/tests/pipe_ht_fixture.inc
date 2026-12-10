// Appended to the backend by pipe_ht_test.py so the fixture uses its real lock,
// probe, install and teardown helpers without creating Vulkan objects.
#include <sched.h>

enum { PIPE_FIXTURE_N = 336, PIPE_FIXTURE_READS = 1024 };
static struct nvn_gpu_pipe_s fixture_nodes[PIPE_FIXTURE_N];
static unsigned fixture_checks, fixture_fails;

static void fixture_expect(int ok, const char *name) {
    fixture_checks++;
    if (!ok) { fixture_fails++; printf("FAIL: %s\n", name); }
}

static nvn_gpu_pipe_desc fixture_desc(unsigned id) {
    nvn_gpu_pipe_desc d = {0};
    d.prim = NVN_DRAW_PRIMITIVE_TRIANGLES;
    d.chmask.mask = id;
    return d;
}

static void fixture_reset(int mode) {
    pthread_mutex_lock(&g_mu);
    g.pipes = NULL;
    pipe_ht_drop();
    nvn_vk_dbg_pipe_test_mode(mode);
    pthread_mutex_unlock(&g_mu);
    fixture_expect(!nvn_vk_dbg_pipe_stat(0) && !nvn_vk_dbg_pipe_stat(1), "reset clears slots and count");
}

static void fixture_add(unsigned i, nvn_gpu_pipe_desc d, uint32_t hash) {
    pthread_mutex_lock(&g_mu);
    struct nvn_gpu_pipe_s *p = &fixture_nodes[i];
    p->key = d;
    p->hash = hash;
    p->cshader = NULL;
    p->all_next = g.pipes;
    g.pipes = p;
    pipe_ht_add(p);
    pthread_mutex_unlock(&g_mu);
}

static void fixture_add_id(unsigned i) {
    const nvn_gpu_pipe_desc d = fixture_desc(i);
    fixture_add(i, d, pipe_hash(&d));
}

static struct nvn_gpu_pipe_s *fixture_find(nvn_gpu_pipe_desc d) {
    pthread_mutex_lock(&g_mu);
    struct nvn_gpu_pipe_s *hit = pipe_find_locked(&d);
    pthread_mutex_unlock(&g_mu);
    return hit;
}

static void fixture_growth_and_collisions(void) {
    fixture_reset(4);
    for (unsigned i = 0; i < 8; i++) fixture_add_id(i);
    fixture_expect(nvn_vk_dbg_pipe_stat(0) == 16, "initial sixteen slots");
    fixture_add_id(8);
    fixture_expect(nvn_vk_dbg_pipe_stat(0) == 32, "grow at half occupancy");

    fixture_reset(4);
    nvn_gpu_pipe_desc target, bucket;
    unsigned id = 1;
    do { target = fixture_desc(id++); } while ((pipe_hash(&target) & 15u) != 15u);
    const uint32_t ph = pipe_hash(&target);
    do { bucket = fixture_desc(id++); } while ((pipe_hash(&bucket) & 15u) != 15u || pipe_hash(&bucket) == ph);
    fixture_add(0, bucket, pipe_hash(&bucket)); // Same home slot, different hash.
    fixture_add(1, fixture_desc(id), ph);      // Identical hash, different descriptor.
    fixture_add(2, target, ph);
    const uint64_t steps = nvn_vk_dbg_pipe_stat(4), cmp = nvn_vk_dbg_pipe_stat(2);
    fixture_expect(fixture_find(target) == &fixture_nodes[2], "probe wraps past both collisions");
    fixture_expect(nvn_vk_dbg_pipe_stat(4) - steps == 3 && nvn_vk_dbg_pipe_stat(2) - cmp == 2,
                   "only matching hashes compare the descriptor");
    const uint64_t hits = nvn_vk_dbg_pipe_stat(3);
    fixture_expect(!fixture_find(fixture_desc(id + 1)) && nvn_vk_dbg_pipe_stat(3) == hits, "empty-slot miss does not count");
}

static void fixture_allocation_failure(void) {
    fixture_reset(12);
    for (unsigned i = 0; i < 16; i++) fixture_add_id(i);
    uint64_t steps = nvn_vk_dbg_pipe_stat(4);
    fixture_expect(fixture_find(fixture_desc(0)) == &fixture_nodes[0] && nvn_vk_dbg_pipe_stat(4) - steps == 16,
                   "full table uses complete list");
    for (unsigned i = 16; i < 32; i++) fixture_add_id(i);
    fixture_expect(nvn_vk_dbg_pipe_stat(0) == 16 && nvn_vk_dbg_pipe_stat(1) == 32, "failed growth keeps sixteen slots");

    // The list also owns compute pipelines, which do not belong in the graphics table.
    pthread_mutex_lock(&g_mu);
    struct nvn_gpu_pipe_s *compute = &fixture_nodes[PIPE_FIXTURE_N - 1];
    static struct nvn_gpu_shader_s cs;
    compute->cshader = &cs;
    compute->key = fixture_desc(123456);
    compute->hash = pipe_hash(&compute->key);
    compute->all_next = g.pipes;
    g.pipes = compute;
    pthread_mutex_unlock(&g_mu);

    fixture_expect(fixture_find(fixture_desc(30)) == &fixture_nodes[30], "unindexed pipe found after failed growth");
    nvn_vk_dbg_pipe_test_mode(4);
    fixture_add_id(32);
    fixture_expect(nvn_vk_dbg_pipe_stat(0) == 128, "recovery restores half occupancy");
    for (unsigned i = 0; i <= 32; i++)
        fixture_expect(fixture_find(fixture_desc(i)) == &fixture_nodes[i], "recovery restores every graphics pipe");
    fixture_expect(!fixture_find(compute->key), "recovery excludes compute pipelines");

    nvn_vk_dbg_pipe_test_mode(1);
    steps = nvn_vk_dbg_pipe_stat(4);
    fixture_expect(fixture_find(fixture_desc(0)) == &fixture_nodes[0] && nvn_vk_dbg_pipe_stat(4) - steps == 34,
                   "forced scan retains complete-list accounting");

    fixture_reset(2);
    for (unsigned i = 0; i < 3; i++) fixture_add_id(i);
    fixture_expect(!nvn_vk_dbg_pipe_stat(0) && fixture_find(fixture_desc(1)) == &fixture_nodes[1],
                   "initial allocation failure uses complete list");
    nvn_vk_dbg_pipe_test_mode(4);
    fixture_add_id(3);
    fixture_expect(nvn_vk_dbg_pipe_stat(0) == 16 && fixture_find(fixture_desc(1)) == &fixture_nodes[1],
                   "first successful allocation includes older pipes");
}

static _Atomic unsigned fixture_ready;
static _Atomic int fixture_start, fixture_done, fixture_worker_failed;
static void fixture_wait(void) {
    atomic_fetch_add(&fixture_ready, 1);
    while (!atomic_load(&fixture_start)) sched_yield();
}

static void *fixture_writer(void *unused) {
    (void)unused;
    fixture_wait();
    for (unsigned i = 8; i < PIPE_FIXTURE_N - 1; i++) {
        fixture_add_id(i);
        sched_yield();
    }
    atomic_store(&fixture_done, 1);
    return NULL;
}

static void *fixture_reader(void *unused) {
    (void)unused;
    fixture_wait();
    for (unsigned i = 0; i < PIPE_FIXTURE_READS; i++)
        if (fixture_find(fixture_desc(i & 7u)) != &fixture_nodes[i & 7u]) atomic_store(&fixture_worker_failed, 1);
    return NULL;
}

static void *fixture_stats(void *unused) {
    (void)unused;
    fixture_wait();
    uint64_t previous[3] = {0};
    do {
        for (int i = 0; i < 3; i++) {
            const uint64_t next = nvn_vk_dbg_pipe_stat(i + 2);
            if (next < previous[i]) atomic_store(&fixture_worker_failed, 1);
            previous[i] = next;
        }
    } while (!atomic_load(&fixture_done));
    return NULL;
}

static void fixture_concurrent(void) {
    fixture_reset(4);
    for (unsigned i = 0; i < 8; i++) fixture_add_id(i);
    const uint64_t start = nvn_vk_dbg_pipe_stat(3);
    pthread_t workers[5];
    if (pthread_create(&workers[0], NULL, fixture_writer, NULL) ||
        pthread_create(&workers[1], NULL, fixture_stats, NULL)) abort();
    for (unsigned i = 2; i < 5; i++) if (pthread_create(&workers[i], NULL, fixture_reader, NULL)) abort();
    while (atomic_load(&fixture_ready) != 5) sched_yield();
    atomic_store(&fixture_start, 1);
    for (unsigned i = 0; i < 5; i++) if (pthread_join(workers[i], NULL)) abort();
    fixture_expect(!atomic_load(&fixture_worker_failed), "concurrent lookup, growth and statistics");
    fixture_expect(nvn_vk_dbg_pipe_stat(0) == 1024 && nvn_vk_dbg_pipe_stat(3) - start == 3 * PIPE_FIXTURE_READS,
                   "no hits lost under concurrent lookups");
}

int main(void) {
    fixture_growth_and_collisions();
    fixture_allocation_failure();
    fixture_concurrent();
    fixture_reset(0);
    fixture_expect(!fixture_find(fixture_desc(1)), "old pipe absent after reset");
    printf("pipe hash table: %u checks, %u failures\n", fixture_checks, fixture_fails);
    return fixture_fails != 0;
}
