// SPDX-License-Identifier: Apache-2.0
// 不链接 rp_pass.c 的图形夹具使用同语义的游戏屏障账；合并后取走清零，不伪造已发屏障。
#pragma once
#include "rp_exec.h"
#include <string.h>
// 这些夹具没有待折清除，flush 会结束它们各自实际打开的通道。
#ifndef REPLAY_FIXTURE_OWN_PASS_END   // 自带通道替身的夹具（t_replay_gs_topology.c 按 pass_open 收通道）先定义它再包含本头
void rp_pass_end(nvn_gpu_cmd cmd) { rp_pass_flush(cmd); }
#endif
static uint32_t fixture_pending_barriers;
void rp_pass_barrier(uint32_t bits) { fixture_pending_barriers |= bits; }
// 前光栅写同址的通道账（rp_pass.c rp_pass_sb_hit）：这些夹具不测它，一律「不相交、不拆」
int rp_pass_sb_hit(uint64_t lo, uint64_t hi) { (void)lo; (void)hi; return 0; } void rp_pass_sb_note(uint64_t lo, uint64_t hi) { (void)lo; (void)hi; }
void rp_pass_sb_note_batch(const uint64_t *lo, const uint64_t *hi, int n) { (void)lo; (void)hi; (void)n; }
int rp_pass_has_draws(void) { return 0; } void rp_pass_order_split(nvn_gpu_cmd c) { (void)c; }
uint32_t rp_pass_take_barrier(void) {
    uint32_t bits = fixture_pending_barriers; fixture_pending_barriers = 0; return bits;
}
// 首遇推演（rp_pass.c rp_pass_peek_*，rp_draw.c rp_peek.inc 调）：本夹具不链 rp_pass.c，推演不出任何目标，首遇管线照真绘制现建
void rp_pass_peek_init(struct rp_pass_peek *k) { memset(k, 0, sizeof *k); }
int rp_pass_peek_set_rt(struct rp_pass_peek *k, const p_set_rt *r) { (void)k; (void)r; return 0; }
void rp_pass_peek_end(struct rp_pass_peek *k, int ds_cleared) { (void)k; (void)ds_cleared; }
int rp_pass_peek_draw(struct rp_pass_peek *k, uint32_t color_write_mask, int uses_ds, const void *rec, uint32_t chmask, uint8_t *colors, int *ds_att) {
    (void)k; (void)color_write_mask; (void)uses_ds; (void)rec; (void)chmask; *colors = 0; *ds_att = 0; return 0;
}
