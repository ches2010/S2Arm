// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// 编入 HLE 的真实地址表与锁，记录读锁次数来证明命中没有回到二分路径。
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static _Thread_local unsigned read_locks;
static _Thread_local int probe_rdlock, pause_move;
static _Atomic int writer_in_move, reader_trying_lock;
static int count_rdlock(pthread_rwlock_t *lock) {
    read_locks++;
    if (probe_rdlock) atomic_store(&reader_trying_lock, 1);
    return pthread_rwlock_rdlock(lock);
}
static void *pause_memmove(void *dst, const void *src, size_t len) {
    if (pause_move) {
        atomic_store(&writer_in_move, 1);
        while (!atomic_load(&reader_trying_lock)) sched_yield();
    }
    return memmove(dst, src, len);
}
#define pthread_rwlock_rdlock count_rdlock
#undef memmove
#define memmove pause_memmove
#define LOG(...) do { if (0) fprintf(stderr, __VA_ARGS__); } while (0)
#include "gva_under_test.inc"
#undef pthread_rwlock_rdlock
#undef memmove

#define CHECK(ok, why) do { if (!(ok)) { fprintf(stderr, "FAIL ga2ca: %s (line %d)\n", why, __LINE__); exit(1); } } while (0)
#define CPU_A UINT64_C(0x12000000)
#define CPU_B UINT64_C(0x24000000)

static void hot(void) {
    const uint64_t n = 0x24000;
    uint64_t g = gva_alloc(CPU_A, n);
    CHECK(g == GVA_LO, "first pool at window start");
    unsigned cold = read_locks;
    CHECK(nvn_ga2ca(g + 1) == CPU_A + 1, "cold translate");
    CHECK(read_locks == cold + 1, "cold lookup takes the read lock");
    unsigned warm = read_locks;
    CHECK(nvn_ga2ca(g) == CPU_A, "inclusive start");
    CHECK(nvn_ga2ca(g + n) == CPU_A + n, "inclusive unmapped-next tail");
    CHECK(nvn_ga2ca(g + 0x1234) == CPU_A + 0x1234, "reuse across offsets");
    CHECK(nvn_ga2ca(CPU_A) == CPU_A && nvn_ga2ca(GVA_HI) == GVA_HI, "out-of-window passthrough");
    CHECK(read_locks == warm, "warm interval uses zero read locks");
    CHECK(nvn_ga2ca(g + n + 1) == g + n + 1, "one byte past the tail");
    printf("ga2ca hot: cold locks=%u, warm locks=0, inclusive tail correct\n", warm - cold);
}

static void multi(void) {
    uint64_t g[8];
    for (unsigned i = 0; i < 8; i++) {
        g[i] = gva_alloc(CPU_A + i * 0x100000, 0x10000);
        CHECK(g[i], "allocate eight disjoint ranges");
    }
    unsigned cold = read_locks;
    for (unsigned i = 0; i < 8; i++)
        CHECK(nvn_ga2ca(g[i]) == CPU_A + i * 0x100000, "fill each range");
    unsigned warm = read_locks;
    for (unsigned round = 0; round < 128; round++)
        for (unsigned i = 0; i < 8; i++)
            CHECK(nvn_ga2ca(g[i] + round) == CPU_A + i * 0x100000 + round, "alternate eight warm ranges");
    CHECK(warm - cold == 8 && read_locks == warm, "1024 interleaved lookups take zero read locks");
    puts("ga2ca multi: 8 cold / 1024 interleaved warm, locks=8/0");
}

static void extend(void) {
    uint64_t a = gva_alloc(CPU_A, 0x24000), b = gva_alloc(CPU_B, 0x1000);
    CHECK(nvn_ga2ca(a) == CPU_A, "warm old extent");
    CHECK(gva_extend(a, b - a), "expand exactly up to next base");
    unsigned locks = read_locks;
    CHECK(nvn_ga2ca(a) == CPU_A && read_locks == locks + 1, "extend invalidates old interval");
    locks = read_locks;
    CHECK(nvn_ga2ca(b - 1) == CPU_A + (b - a) - 1 && read_locks == locks, "extended byte hits without locking");
    CHECK(nvn_ga2ca(b) == CPU_B, "next pool wins at shared endpoint");
    CHECK(nvn_ga2ca(b + 0x1000) == CPU_B + 0x1000, "isolated right endpoint translates");
    CHECK(!gva_extend(a, b - a + 1), "overlapping extension rejected");
    puts("ga2ca extend: warmed new end, next start wins");
}

static void reuse(void) {
    uint64_t a = gva_alloc(CPU_A, 0x24000);
    CHECK(nvn_ga2ca(a + 7) == CPU_A + 7, "warm before allocation");
    uint64_t b = gva_alloc(CPU_B, 0x1000);
    unsigned locks = read_locks;
    CHECK(b > a && nvn_ga2ca(a + 7) == CPU_A + 7 && read_locks == locks + 1, "alloc publishes a fresh table generation");
    gva_free(a);
    CHECK(nvn_ga2ca(a + 7) == a + 7, "free invalidates the retired interval");
    CHECK(gva_alloc(CPU_B + 0x100000, 0x24000) == a, "reuse the same GPU base");
    CHECK(nvn_ga2ca(a + 7) == CPU_B + 0x100000 + 7, "reused GPU base uses the new CPU base");
    puts("ga2ca reuse: alloc, free and same-base reallocation correct");
}

static void restore(void) {
    uint64_t a = gva_alloc(CPU_A, 0x24000), b = a + 0x20000;
    CHECK(nvn_ga2ca(a + 7) == CPU_A + 7, "warm before restore");
    const uint64_t records[] = {a, CPU_B, 0x20000, b, 0, 0x1000};
    nvn_gva_restore(records, 2);
    CHECK(nvn_ga2ca(a + 7) == CPU_B + 7, "restore discards old memo");
    unsigned miss = read_locks;
    for (unsigned i = 0; i < 3; i++)
        CHECK(nvn_ga2ca(b) == b, "zero CPU base blocks preceding tail and falls through");
    CHECK(read_locks == miss + 3, "zero CPU base is never cached");
    nvn_gva_restore(NULL, 0);
    CHECK(nvn_ga2ca(a + 7) == a + 7, "empty restore clears the table and memo");
    puts("ga2ca restore: replacement, empty reset and three uncached c=0 lookups correct");
}

static void *paused_free(void *arg) {
    pause_move = 1;
    gva_free(*(const uint64_t *)arg);
    return NULL;
}

static void writer_overlap(void) {
    uint64_t g = gva_alloc(CPU_A, 0x24000);
    CHECK(nvn_ga2ca(g + 7) == CPU_A + 7, "warm before an overlapping free");
    pthread_t writer;
    CHECK(!pthread_create(&writer, NULL, paused_free, &g), "start paused writer");
    while (!atomic_load(&writer_in_move)) sched_yield();
    unsigned locks = read_locks;
    probe_rdlock = 1;
    CHECK(nvn_ga2ca(g + 7) == g + 7, "in-progress free makes the reader wait for the new table");
    probe_rdlock = 0;
    CHECK(read_locks == locks + 1, "writer overlap takes the locked path");
    CHECK(!pthread_join(writer, NULL), "join paused writer");
    puts("ga2ca writer-overlap: warmed reader waited for free, locks=1");
}

enum { READERS = 4, CHANGES = 5000, LOOKUPS = 120000 };
static _Atomic unsigned writer_seq;
static _Atomic unsigned ready, observed_first_write;
static unsigned stable_checks[READERS];

static uint64_t expected_cpu(unsigned change) {
    return change & 1 ? CPU_A : CPU_B;
}

static void *read_thread(void *arg) {
    unsigned id = *(const unsigned *)arg;
    CHECK(nvn_ga2ca(GVA_LO + 7) == CPU_B + 7, "readers start with the old cache");
    atomic_fetch_add(&ready, 1);
    // The writer waits after the first change so every TLS cache must observe a new generation.
    while (atomic_load(&writer_seq) < 2) sched_yield();
    CHECK(nvn_ga2ca(GVA_LO + 7) == CPU_A + 7, "another thread's completed write invalidates TLS");
    atomic_fetch_add(&observed_first_write, 1);
    unsigned stable = 0;
    for (unsigned i = 0; i < LOOKUPS; i++) {
        unsigned before = atomic_load(&writer_seq);
        uint64_t actual = nvn_ga2ca(GVA_LO + 7);
        unsigned after = atomic_load(&writer_seq);
        CHECK(actual == CPU_A + 7 || actual == CPU_B + 7, "reader sees a complete mapping during write");
        if (before == after && !(after & 1)) {
            CHECK(actual == expected_cpu(after / 2) + 7, "reader sees the last completed mapping");
            stable++;
        }
    }
    stable_checks[id] = stable;
    return NULL;
}

static void concurrent(void) {
    const uint64_t initial[] = {GVA_LO, CPU_B, 0x4000};
    nvn_gva_restore(initial, 1);
    pthread_t threads[READERS];
    unsigned ids[READERS];
    for (unsigned i = 0; i < READERS; i++) {
        ids[i] = i;
        CHECK(!pthread_create(&threads[i], NULL, read_thread, &ids[i]), "start reader");
    }
    while (atomic_load(&ready) < READERS) sched_yield();
    for (unsigned i = 1; i <= CHANGES; i++) {
        uint64_t records[] = {GVA_LO, expected_cpu(i), 0x4000};
        atomic_fetch_add(&writer_seq, 1);
        nvn_gva_restore(records, 1);
        uint64_t temp = gva_alloc(0x38000000, 0x1000);
        CHECK(temp, "concurrent allocation");
        CHECK(gva_extend(GVA_LO, 0x8000), "concurrent extension");
        gva_free(temp);
        atomic_fetch_add(&writer_seq, 1);
        if (i == 1)
            while (atomic_load(&observed_first_write) < READERS) sched_yield();
    }
    unsigned stable = READERS;
    for (unsigned i = 0; i < READERS; i++) {
        CHECK(!pthread_join(threads[i], NULL), "join reader");
        stable += stable_checks[i];
    }
    CHECK(stable, "at least one fully observed writer generation");
    printf("ga2ca concurrent: %d readers x %d lookups, %d write rounds, %u stable checks\n",
           READERS, LOOKUPS, CHANGES, stable);
}

int main(int argc, char **argv) {
    const struct { const char *name; void (*test)(void); } tests[] = {
        {"hot", hot}, {"multi", multi}, {"extend", extend}, {"reuse", reuse},
        {"restore", restore}, {"writer-overlap", writer_overlap}, {"concurrent", concurrent},
    };
    for (unsigned i = 0; i < sizeof tests / sizeof tests[0]; i++) {
        if (argc > 1 && strcmp(argv[1], tests[i].name)) continue;
        tests[i].test();
        nvn_gva_restore(NULL, 0);
    }
    if (argc == 1) puts("✓ t_nvn_ga2ca_memo：全过");
    return 0;
}
