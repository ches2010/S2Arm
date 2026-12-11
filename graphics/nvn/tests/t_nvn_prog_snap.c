// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// 门禁间接：graphics/nvn/tests/prog_snap_mutation_test.py 将生产快照及 pin 区段放在同一翻译单元，检查静态状态。
#include "nvn_obj.h"
#include "nvn_program_pins.h"
#include <pthread.h>
#include <sched.h>
#include <stddef.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <unistd.h>

#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "FAIL t_nvn_prog_snap:%d: %s\n", __LINE__, #expr); exit(1); \
} } while (0)
#define LOG(...) ((void)fprintf(stderr, __VA_ARGS__))
#define die(...) abort()
#include "prog_snap_source.inc"

static void collision(void) {
    size_t page = (size_t)sysconf(_SC_PAGESIZE);
    psnap_ent *wrong = mmap(NULL, page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    CHECK(wrong != MAP_FAILED && sizeof *wrong <= page);
    psnap_tab *t = calloc(1, sizeof *t + 8 * sizeof t->slot[0]);
    CHECK(t);
    t->cap = 8;
    wrong->snap.serial = 1;
    psnap_ent correct = {0};
    uint64_t serial = 2;
    while ((ps_hash(serial) & 7) != (ps_hash(wrong->snap.serial) & 7)) serial++;
    correct.snap.serial = serial;
    prog_keys_t keys = {0};
    atomic_init(&correct.ks, &keys);
    ps_place(t, wrong);
    ps_place(t, &correct);
    atomic_store_explicit(&g_ps_tab, t, memory_order_release);
    CHECK(mprotect(wrong, page, PROT_NONE) == 0);
    fputs("collision: wrong entry protected\n", stderr);
    CHECK(nvn_prog_snap_get(serial, NULL, NULL, NULL) == &correct.snap);
    atomic_store_explicit(&g_ps_tab, NULL, memory_order_release);
    CHECK(munmap(wrong, page) == 0);
    free(t);
}

#ifndef PSNAP_BASELINE
enum { FIRST_SERIAL = 100, N_SERIALS = 4097, READERS = 4 };
static _Atomic int readers_seen, writer_done;
static _Atomic int pin_waiting, pin_continue;
static int pin_attempts, unpins;

int s2a_source_pin_key(const uint8_t key[8], struct s2a_source_pin_ref *out) {
    pin_attempts++;
    *out = (struct s2a_source_pin_ref){0};
    memcpy(out->key, key, 8);
    out->slot = key[0];
    if (key[0] == 7) {
        atomic_store_explicit(&pin_waiting, 1, memory_order_release);
        while (!atomic_load_explicit(&pin_continue, memory_order_acquire)) sched_yield();
    }
    return 0;
}

int s2a_source_unpin_ref(const struct s2a_source_pin_ref *ref) {
    CHECK(ref->slot == ref->key[0]);
    unpins++;
    return 0;
}

static uint8_t key_byte(uint64_t serial, int st, int j) {
    return (uint8_t)(serial + st * 31 + j);
}

static void put(uint64_t serial, int st) {
    uint8_t keys[6][8] = {0}, stage[6];
    memset(stage, 0xff, sizeof stage);
    stage[st] = (uint8_t)st;
    for (int j = 0; j < 8; j++) keys[st][j] = key_byte(serial, st, j);
    prog_t p = {.serial = serial, .nstage = 3};
    p.sd[0].data = serial * 8;
    p.sd[0].control = &p;
    prog_snap_put(&p, keys, (uint8_t)(1u << st), stage);
}

static const prog_t *read_snap(uint64_t serial) {
    uint8_t keys[6][8], ok, stage[6];
    const prog_t *p = nvn_prog_snap_get(serial, keys, &ok, stage);
    if (!p) return NULL;
    CHECK(p->serial == serial && p->nstage == 3 && p->sd[0].data == serial * 8);
    CHECK(p->magic == MAGIC('P', 'R', 'O', 'G') && !p->sd[0].control);
    CHECK(ok == 1 || ok == 3 || ok == 7);
    for (int st = 0; st < 6; st++) {
        int has = (ok >> st) & 1;
        CHECK(stage[st] == (has ? st : 0xff));
        for (int j = 0; j < 8; j++) CHECK(keys[st][j] == (has ? key_byte(serial, st, j) : 0));
    }
    return p;
}

struct reader {
    unsigned index, reads, hits;
    const prog_t *first;
};

static void *read_concurrently(void *arg) {
    struct reader *r = arg;
    CHECK(read_snap(FIRST_SERIAL) == r->first);
    atomic_fetch_add_explicit(&readers_seen, 1, memory_order_release);
    uint32_t probe = r->index + 1;
    while (!atomic_load_explicit(&writer_done, memory_order_acquire) || r->reads < 256) {
        probe = probe * UINT32_C(1664525) + UINT32_C(1013904223);
        if (read_snap(FIRST_SERIAL + probe % N_SERIALS)) r->hits++;
        CHECK(read_snap(FIRST_SERIAL) == r->first);
        r->reads++;
    }
    return NULL;
}

static void tables(void) {
    put(FIRST_SERIAL, 0);
    psnap_tab *initial = atomic_load_explicit(&g_ps_tab, memory_order_acquire);
    psnap_slab *first_slab = g_ps_slab;
    psnap_ent *e = ps_find(initial, FIRST_SERIAL);
    CHECK(e == &first_slab->entries[0]);
    const prog_keys_t *first = atomic_load_explicit(&e->ks, memory_order_acquire);
    CHECK(first == &e->ks_init && !g_ps_keys);
    CHECK(first->ok == 1 && first->stage[1] == 0xff);
    CHECK((uintptr_t)&e->snap.serial < (uintptr_t)first);
    CHECK((uintptr_t)first + sizeof *first - (uintptr_t)&e->snap.serial <= 72);

    struct reader readers[READERS] = {0};
    pthread_t threads[READERS];
    for (unsigned i = 0; i < READERS; i++) {
        readers[i].index = i;
        readers[i].first = &e->snap;
        CHECK(!pthread_create(&threads[i], NULL, read_concurrently, &readers[i]));
    }
    while (atomic_load_explicit(&readers_seen, memory_order_acquire) != READERS) sched_yield();
    put(FIRST_SERIAL, 1);
    const prog_keys_t *second = atomic_load_explicit(&e->ks, memory_order_acquire);
    CHECK(second != first && second->ok == 3 && first->ok == 1);
    put(FIRST_SERIAL, 2);
    const prog_keys_t *third = atomic_load_explicit(&e->ks, memory_order_acquire);
    CHECK(third != second && third != first && third->ok == 7 && second->ok == 3);
    put(FIRST_SERIAL, 0);
    CHECK(atomic_load_explicit(&e->ks, memory_order_acquire) == third);

    for (uint64_t i = 1; i < N_SERIALS; i++) {
        put(FIRST_SERIAL + i, 0);
        if (i < PSNAP_SLAB_SIZE) {
            CHECK(ps_find(initial, FIRST_SERIAL + i) == &first_slab->entries[i]);
        }
    }
    atomic_store_explicit(&writer_done, 1, memory_order_release);
    unsigned reads = 0, hits = 0;
    for (unsigned i = 0; i < READERS; i++) {
        CHECK(!pthread_join(threads[i], NULL));
        reads += readers[i].reads;
        hits += readers[i].hits;
    }
    CHECK(reads >= READERS * 256 && hits > 0);
    CHECK(first->ok == 1 && second->ok == 3 && third->ok == 7);
    CHECK(g_ps_n == N_SERIALS && g_ps_keys->older && !g_ps_keys->older->older);
    psnap_tab *last = atomic_load_explicit(&g_ps_tab, memory_order_acquire);
    unsigned table_count = 0, slab_count = 0;
    for (psnap_tab *t = last; t; t = t->older) table_count++;
    for (psnap_slab *s = g_ps_slab; s; s = s->older) slab_count++;
    CHECK(last->cap == 16384 && table_count == 5 && slab_count == 65);
    CHECK(ps_find(initial, FIRST_SERIAL) == e && read_snap(FIRST_SERIAL) == &e->snap);
    for (uint64_t i = FIRST_SERIAL; i < FIRST_SERIAL + N_SERIALS; i++) {
        psnap_ent *item = ps_find(last, i);
        CHECK(item && read_snap(i) == &item->snap);
        if (i != FIRST_SERIAL) CHECK(atomic_load_explicit(&item->ks, memory_order_acquire) == &item->ks_init);
    }
    CHECK(!read_snap(FIRST_SERIAL + N_SERIALS));
    printf("PASS %d entries, %u slabs, %u tables, %u parallel reads (%u hits), two immutable key updates\n",
           N_SERIALS, slab_count, table_count, reads, hits);
}

static int owner, copy;
static void *late_pin(void *arg) {
    const uint8_t key[8] = {7};
    prog_source_pin(*(const uint64_t *)arg, &copy, key);
    return NULL;
}

static void pins(void) {
    const uint64_t serial = FIRST_SERIAL;
    const uint8_t key[8] = {1};
    struct s2a_source_pin_ref extra = {.slot = 1, .key = {1}};
    psnap_ent *e = ps_find(atomic_load_explicit(&g_ps_tab, memory_order_acquire), serial);
    CHECK(!e->pins);
    prog_source_pin(serial, &copy, key);
    CHECK(e->pins && e->pins->owner == &copy && e->pins->n == 1 && pin_attempts == 1);
    prog_pin_set_owner(serial, &owner);
    CHECK(e->pins->owner == &owner);
    prog_source_pin(serial, &copy, key);
    CHECK(pin_attempts == 1);
    prog_pin_add(serial, &copy, &extra);
    CHECK(unpins == 1 && e->pins->n == 1);
    prog_pin_release(serial, &copy);
    CHECK(unpins == 1 && e->pins->n == 1 && !e->pins->released);

    pthread_t thread;
    CHECK(!pthread_create(&thread, NULL, late_pin, (void *)&serial));
    while (!atomic_load_explicit(&pin_waiting, memory_order_acquire)) sched_yield();
    prog_pin_release(serial, &owner);
    CHECK(unpins == 2 && e->pins == &g_ps_pins_released);
    atomic_store_explicit(&pin_continue, 1, memory_order_release);
    CHECK(!pthread_join(thread, NULL));
    CHECK(unpins == 3 && pin_attempts == 2);
    prog_pin_set_owner(serial, &copy);
    prog_source_pin(serial, &copy, key);
    prog_pin_release(serial, &owner);
    CHECK(unpins == 3 && pin_attempts == 2 && !e->pins->n && e->pins->released);

    // SetShaders 可以先登记归属，直到 retire 都没有拿过任何源引用。
    prog_pin_set_owner(serial + 1, &owner);
    prog_pin_release(serial + 1, &owner);
    psnap_ent *empty = ps_find(atomic_load_explicit(&g_ps_tab, memory_order_acquire), serial + 1);
    CHECK(empty->pins == &g_ps_pins_released && unpins == 3);
    puts("PASS pins owner, copy, duplicate, retirement and racing late add");
}
#endif

int main(void) {
    collision();
    puts("PASS t_nvn_prog_snap collision");
#ifndef PSNAP_BASELINE
    tables();
    pins();
    printf("PASS layout entry=%zu slot=%zu serial=%zu ks=%zu ks_init=%zu pins=%zu\n",
           sizeof(psnap_ent), sizeof(psnap_slot), offsetof(psnap_ent, snap.serial),
           offsetof(psnap_ent, ks), offsetof(psnap_ent, ks_init), offsetof(psnap_ent, pins));
#endif
    puts("✓ t_nvn_prog_snap：全过");
    return 0;
}
