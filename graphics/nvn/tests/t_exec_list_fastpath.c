// SPDX-License-Identifier: Apache-2.0
// 复用回放替身，给这个可执行文件单独接上 epoch 平台入口。
#include <inttypes.h>
#include <stdatomic.h>
#include "runtime/include/s2a_t_result.h"

#define main replay_suite_main
#include <t_nvn_replay.c>
#undef main

static _Atomic unsigned epoch;
static int expose_epoch = 1;
static unsigned polls, epoch_queries, quiesces;
unsigned test_exec_draw_adds;

static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cv = PTHREAD_COND_INITIALIZER;
static enum { IDLE, FIRST, PUBLISHED, PARKED, SECOND } phase;
static int parked_before_second;

const _Atomic unsigned *nvn_plat_safepoint_epoch_ptr(void) {
    epoch_queries++;
    return expose_epoch ? &epoch : NULL;
}

void nvn_plat_safepoint_quiesce(void (*quiesce)(void)) {
    polls++;
    if (!atomic_load_explicit(&epoch, memory_order_acquire)) {
        nvn_plat_safepoint();
        return;
    }
    quiesce();
    quiesces++;
    pthread_mutex_lock(&mu);
    if (phase == PUBLISHED) {
        phase = PARKED;
        pthread_cond_signal(&cv);
        while (atomic_load_explicit(&epoch, memory_order_relaxed))
            pthread_cond_wait(&cv, &mu);
    }
    pthread_mutex_unlock(&mu);
}

static void *writer(void *unused) {
    (void)unused;
    pthread_mutex_lock(&mu);
    while (phase == IDLE) pthread_cond_wait(&cv, &mu);
    atomic_store_explicit(&epoch, 1, memory_order_release);
    phase = PUBLISHED;
    pthread_cond_signal(&cv);
    while (phase == PUBLISHED) pthread_cond_wait(&cv, &mu);
    parked_before_second = phase == PARKED;
    atomic_store_explicit(&epoch, 0, memory_order_release);
    pthread_cond_signal(&cv);
    pthread_mutex_unlock(&mu);
    return NULL;
}

int test_exec_state_op(uint32_t op, const void *a, uint32_t size) {
    int ok = rp_state_op(op, a, size);
    if (op != OP_SET_PATCH_SIZE) return ok;
    pthread_mutex_lock(&mu);
    if (phase == IDLE && rp_S.patch_size == 11) {
        phase = FIRST;
        pthread_cond_signal(&cv);
        while (phase == FIRST) pthread_cond_wait(&cv, &mu);
    } else if (rp_S.patch_size == 12) {
        phase = SECOND;
        pthread_cond_signal(&cv);
    }
    pthread_mutex_unlock(&mu);
    return ok;
}

static void t_epoch_publish(void) {
    pthread_t t;
    if (pthread_create(&t, NULL, writer, NULL)) exit(2);
    stream s = {0};
    ((p_set_patch_size *)put(&s, OP_SET_PATCH_SIZE, sizeof(p_set_patch_size)))->size = 11;
    ((p_set_patch_size *)put(&s, OP_SET_PATCH_SIZE, sizeof(p_set_patch_size)))->size = 12;
    end(&s);
    quiesces = 0;
    nvn_be_exec(s.b);
    if (pthread_join(t, NULL)) exit(2);
    CHECK(parked_before_second && quiesces == 1 && rp_S.patch_size == 12);
    printf("epoch 发布 → 下一条命令前 quiesce/停驻 %u 次，先停驻再执行 %d\n",
           quiesces, parked_before_second);
}

static void t_cold_epoch(unsigned expected_polls, unsigned expected_adds) {
    stream draw = {0}, idx = {0}, state = {0};
    q_draw(&draw);
    p_draw_idx *d = put(&idx, OP_DRAW_IDX, sizeof *d);
    d->prim = 4; d->count = 3; d->itype = 1; d->instances = 1;
    ((p_set_patch_size *)put(&state, OP_SET_PATCH_SIZE, sizeof(p_set_patch_size)))->size = 4;
    uint8_t *list = malloc(500 * (draw.n + idx.n + state.n) + sizeof(op_hdr));
    if (!list) exit(2);
    uint8_t *p = list;
    for (unsigned i = 0; i < 500; i++) {
        const stream *rec = i % 2 ? &idx : &draw;
        memcpy(p, rec->b, rec->n);
        p += rec->n;
        if (i == 499) break;   // 500 笔、499 状态记录、1 END
        memcpy(p, state.b, state.n);
        p += state.n;
    }
    const op_hdr stop = {OP_END, sizeof stop};
    memcpy(p, &stop, sizeof stop);
    const uint64_t before = rp_present_draw_count();
    polls = test_exec_draw_adds = epoch_queries = 0;
    nvn_be_exec(list);
    const uint64_t delta = rp_present_draw_count() - before;
    printf("1,000 条 → 安全点 %u，帧账原子加 %u，绘制 %" PRIu64 "，入口取指针 %u\n",
           polls, test_exec_draw_adds, delta, epoch_queries);
    CHECK(polls == expected_polls);
    CHECK(test_exec_draw_adds == expected_adds && delta == 500);
    CHECK(epoch_queries == (expected_polls == 0));
    free(list);
}

static void t_draw_exits(void) {
    stream outer = {0}, child = {0};
    q_draw(&child);
    const op_hdr bad = {OP_DRAW, 12};
    memcpy(child.b + child.n, &bad, sizeof bad);
    child.n += sizeof bad;
    end(&child);
    q_draw(&outer);
    const uint64_t child_addr = (uintptr_t)child.b;
    memcpy(put(&outer, OP_CALL, sizeof child_addr), &child_addr, sizeof child_addr);
    q_draw(&outer);
    end(&outer);
    const uint64_t before = rp_present_draw_count();
    nvn_unimpl_reset();
    test_exec_draw_adds = 0;
    nvn_be_exec(outer.b);
    CHECK(nvn_unimpl_count("rec", "bad_record") == 1);
    CHECK(rp_present_draw_count() - before == 3);
    CHECK(test_exec_draw_adds == 2);
    test_exec_draw_adds = 0;
    nvn_be_exec(NULL);
    CHECK(test_exec_draw_adds == 0);
}

int main(int argc, char **argv) {
    const int baseline = argc == 2;
    unsigned adds = baseline && strcmp(argv[1], "--baseline-per-draw") == 0 ? 500 : 1;
    t_cold_epoch(baseline ? 1000 : 0, adds);
    expose_epoch = 0;
    t_jump_call();  // 可选入口已链接但返回 NULL
    expose_epoch = 1;
    t_epoch_publish();
    if (adds == 1) t_draw_exits();
    printf("exec_list_fastpath: %d checks, %d failures\n", g_checks, g_fail);
    S2A_T_RESULT("t_exec_list_fastpath", g_fail);
    return g_fail ? 1 : 0;
}
