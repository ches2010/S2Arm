// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// 手机出包的段结论行与降级提示，说明见 ios/onphone_verdict.h。
#import <Foundation/Foundation.h>
#include <stdio.h>
#include <string.h>
#include "onphone_verdict.h"

static int put(NSString *s, char *out, size_t cap) {
    if (!out || !cap) return 0;
    const char *u = s.UTF8String ?: "";
    size_t n = strlen(u);
    if (n >= cap) {   // 按字节截断：退到 UTF-8 字符边界，不留半个汉字
        n = cap - 1;
        while (n > 0 && ((unsigned char)u[n] & 0xC0) == 0x80) n--;
    }
    memcpy(out, u, n); out[n] = 0;
    return (int)n;
}

static NSString *str_of(id o) { return [o isKindOfClass:NSString.class] ? o : @""; }

static NSString *item_text(id it) {   // [名, 数] / [名, 数, 总数] → 「名 数[/总数]」；形状不对 → nil
    if (![it isKindOfClass:NSArray.class]) return nil;
    NSArray *a = it;
    if (a.count < 2 || ![a[0] isKindOfClass:NSString.class] || ![a[1] isKindOfClass:NSNumber.class]) return nil;
    NSString *s = [NSString stringWithFormat:@"%@ %lld", a[0], [a[1] longLongValue]];
    if (a.count >= 3 && [a[2] isKindOfClass:NSNumber.class]) s = [s stringByAppendingFormat:@"/%lld", [a[2] longLongValue]];
    return s;
}

int s2a_opp_verdict(const char *stage, const char *json, char *out, size_t cap) {
    @autoreleasepool {
        NSString *st = @(stage ?: "?");
        NSData *d = json ? [NSData dataWithBytes:json length:strlen(json)] : nil;
        id o = d.length ? [NSJSONSerialization JSONObjectWithData:d options:0 error:nil] : nil;
        NSArray *items = [o isKindOfClass:NSDictionary.class] && [o[@"items"] isKindOfClass:NSArray.class] ? o[@"items"] : nil;
        NSString *first = items.count ? item_text(items[0]) : nil;
        if (!first) return put([NSString stringWithFormat:@"【黄】段 %@ 没交结论（结果里没有 verdict）", st], out, cap);
        if ([items[0][1] longLongValue] == 0) {
            NSString *why = str_of(o[@"zero_why"]);
            return put([NSString stringWithFormat:@"【黄】段 %@ 零产出：%@——%@", st, first, why.length ? why : @"段没交代为什么是 0"], out, cap);
        }
        NSMutableArray *parts = [NSMutableArray array];
        for (id it in items) { NSString *t = item_text(it); if (t) [parts addObject:t]; }
        if ([o[@"flags"] isKindOfClass:NSArray.class])
            for (id f in o[@"flags"]) if ([f isKindOfClass:NSString.class] && [f length]) [parts addObject:f];
        return put([NSString stringWithFormat:@"【结论】段 %@：%@", st, [parts componentsJoinedByString:@"、"]], out, cap);
    }
}

int s2a_opp_degrade_note(const char *fmt, const char *reason, char *out, size_t cap) {
    @autoreleasepool {
        if (!reason || !reason[0]) { if (out && cap) out[0] = 0; return 0; }
        NSString *f = @(fmt ?: ""), *r = @(reason);
        NSRange at = [f rangeOfString:@"%s"];   // 只换这一处占位：不把字符串表当 printf 格式串（原因原文里有 % 也照原样）
        NSString *s = at.location == NSNotFound ? [NSString stringWithFormat:@"%@ %@", f, r] : [f stringByReplacingCharactersInRange:at withString:r];
        return put(s, out, cap);
    }
}

// 段 7 出库各计数器在段内的时间占比（12-09 Mac 判官一款大型 3D 游戏 4 路实测 progress.tsv：翻译与收尾 395 秒、编批库 327 秒，其余几十秒；
//   12-10 起采样模拟并进 main0（S2A.Dsh FsSe），原先 478 秒的「采样模拟变体」两段没有了，按 395 : 327 重分）。
//   原先段内比例取进度文件最后一行，五个计数器各自从 0 数到满，段内进度条反复跑满又回 0；按占比拼成一条随时间走的。段 7 最后 1% 留给基础管线清单
static const struct { const char *name; double lo, hi; } S7[] = {
    {"直连库·直连抽取", 0.00, 0.01}, {"直连库·翻译与收尾", 0.01, 0.54},
    {"直连库·编批库准备·摘要", 0.54, 0.545}, {"直连库·两张表", 0.54, 0.545}, {"直连库·编批库准备·查缓存", 0.545, 0.55},
    {"直连库·编批库（MB）", 0.55, 0.98},
    {"直连库·顶点补齐变体改写", 0.98, 0.985}, {"直连库·顶点补齐变体", 0.985, 0.99},
};
double s2a_opp_s7_frac(const char *phase, long done, long total, long *keys) {
    if (!phase || total <= 0) return -1;
    if (keys && !strcmp(phase, S7[1].name)) *keys = total;   // 翻译与收尾的总数 = 本单着色器数
    for (size_t i = 0; i < sizeof S7 / sizeof S7[0]; i++)
        if (!strcmp(phase, S7[i].name)) { double f = (double)(done < 0 ? 0 : done > total ? total : done) / (double)total; return S7[i].lo + (S7[i].hi - S7[i].lo) * f; }
    return -1;
}

double s2a_opp_eta(int n, const double *prior, const int *done, int cur, double frac, double cur_elapsed, int *rated) {
    double rem = 0; int r = 0;
    for (int i = cur < 0 ? 0 : cur; i < n; i++) {
        if (done[i]) continue;
        if (i == cur) {
            if (frac >= 0.02 && cur_elapsed >= 20) { rem += cur_elapsed * (1 - frac) / frac; r = 1; }
            else rem += prior[i] - cur_elapsed > prior[i] * 0.1 ? prior[i] - cur_elapsed : prior[i] * 0.1;   // 还没速度：先验减已跑，至少留一成
        } else rem += prior[i];
    }
    if (rated) *rated = r;
    return rem;
}

int s2a_opp_test_action(const char *v, const char *docs, char *path, size_t cap) {
    if (path && cap) path[0] = 0;
    if (!v || !*v) return S2A_OPA_NONE;
    static const struct { const char *name; int act; } plain[] = {{"open", S2A_OPA_OPEN}, {"resume", S2A_OPA_RESUME}, {"discard", S2A_OPA_DISCARD}};
    for (size_t i = 0; i < sizeof plain / sizeof plain[0]; i++) if (!strcmp(v, plain[i].name)) return plain[i].act;
    int act = !strncmp(v, "pack:", 5) ? S2A_OPA_PACK : !strncmp(v, "keys:", 5) ? S2A_OPA_KEYS : S2A_OPA_BAD;
    if (act == S2A_OPA_BAD || !docs || !path) return S2A_OPA_BAD;
    const char *rel = v + 5;
    if (!*rel || *rel == '/') return S2A_OPA_BAD;
    for (const char *c = rel; *c;) {   // 逐段看：任何一段是 .. 就拒（不让测试开关指到容器外）
        size_t n = strcspn(c, "/");
        if (n == 2 && c[0] == '.' && c[1] == '.') return S2A_OPA_BAD;
        c += n; while (*c == '/') c++;
    }
    int w = snprintf(path, cap, "%s/%s", docs, rel);
    if (w < 0 || (size_t)w >= cap) { if (cap) path[0] = 0; return S2A_OPA_BAD; }
    return act;
}

int s2a_opp_state_json(const char *run_id, const char *state, const char *gid, int stage, char *out, size_t cap) {
    if (out && cap) out[0] = 0;
    if (!out || !cap || !run_id || !*run_id || !state) return -1;
    static const char *ok[] = {"running", "ok", "fail", "cancelled"}; int known = 0;
    for (size_t i = 0; i < sizeof ok / sizeof ok[0]; i++) known |= !strcmp(state, ok[i]);
    if (!known) return -1;
    @autoreleasepool {
        NSDictionary *d = @{@"run_id": @(run_id), @"state": @(state), @"gid": @(gid ? gid : ""), @"stage": @(stage)};
        NSData *j = [NSJSONSerialization dataWithJSONObject:d options:NSJSONWritingSortedKeys error:nil];
        if (!j || j.length + 1 > cap) return -1;
        memcpy(out, j.bytes, j.length); out[j.length] = 0;
        return (int)j.length;
    }
}
