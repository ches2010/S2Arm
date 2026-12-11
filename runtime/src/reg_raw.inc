// 崩溃时寄存器指向的原始内存（安卓 / 鸿蒙 / 苹果共用这一份；苹果经 crash.c 完整报告、安卓 / 鸿蒙经 crash_android_fatal.inc 致命行之后引入）。
//   12-10 野指针 main+0x136000：游戏缓存函数快路返回「x1 对象里的基址 + x2 缓存项里的偏移」，输出结构在 sp+16；
//   原现场只有寄存器数字，基址、代际字节、缓存项原值一个都没留下，分不清是游戏自己的缓存失效还是宿主改了游戏内存。
// 规则：x0–x28 与 sp 里每个地址 ≥ 0x10000、不在游戏模块里（代码 / 静态数据另有指令原文与「寄存器指向」两段）的，
//   从按 8 对齐处起读 0x40 字节，打 8 个 64 位字；同一起点只打一次（后面的写「同 xN」）。
//   读法两道：ok（映射表核查，整 0x40 字节落在同一可读段才读；NULL = 没有映射表可查）→ rd（经内核读：
//   vm_read_overwrite / process_vm_readv，映射表核查之后被 munmap 也只回失败，不在处理器里二次缺页）。任一道不过就跳过。
// 体积：最多 30 行、每行约 210 字节（最坏约 6.3 KB，单测㉘实测），缓冲上限 8 KB（S2A_REG_RAW_CAP），超出只截断；不分配、不取锁、不用 snprintf，拼进调用方给的缓冲。
#ifndef S2A_REG_RAW_INC
#define S2A_REG_RAW_INC
#define S2A_REG_RAW_CAP 8192
static void s2a_rr_put(char *b, size_t cap, size_t *n, const char *s) { while (*s && *n + 1 < cap) b[(*n)++] = *s++; }
static void s2a_rr_hex(char *b, size_t cap, size_t *n, uint64_t v, int pad) {
    static const char hx[] = "0123456789abcdef"; char t[19]; int k = 0, started = pad;
    t[k++] = '0'; t[k++] = 'x';
    if (pad) k = 0;
    for (int sh = 60; sh >= 0; sh -= 4) { unsigned d = (unsigned)(v >> sh) & 15; if (d || started || sh == 0) { t[k++] = hx[d]; started = 1; } }
    t[k] = 0; s2a_rr_put(b, cap, n, t);
}
static void s2a_rr_name(char *b, size_t cap, size_t *n, int r) {
    if (r == 29) { s2a_rr_put(b, cap, n, "sp"); return; }
    char t[4] = {'x', 0, 0, 0};
    if (r >= 10) { t[1] = (char)('0' + r / 10); t[2] = (char)('0' + r % 10); } else t[1] = (char)('0' + r);
    s2a_rr_put(b, cap, n, t);
}
static size_t s2a_reg_raw_fmt(char *b, size_t cap, const uint64_t x[29], uint64_t sp,
                              int (*in_module)(uint64_t), int (*ok)(uint64_t, size_t), int (*rd)(uint64_t, void *, size_t)) {
    uint64_t seen[30]; int who[30], ns = 0; size_t n = 0;
    for (int r = 0; r <= 29; r++) {
        uint64_t a = r < 29 ? x[r] : sp, st = a & ~7ull, q[8];
        if (a < 0x10000 || (in_module && in_module(a))) continue;
        int dup = -1; for (int i = 0; i < ns; i++) if (seen[i] == st) { dup = who[i]; break; }
        if (dup < 0 && ((ok && !ok(st, sizeof q)) || !rd(st, q, sizeof q))) continue;
        s2a_rr_put(b, cap, &n, "[s2a] 崩溃时寄存器内存："); s2a_rr_name(b, cap, &n, r); s2a_rr_put(b, cap, &n, " "); s2a_rr_hex(b, cap, &n, a, 0);
        if (dup >= 0) { s2a_rr_put(b, cap, &n, " 同 "); s2a_rr_name(b, cap, &n, dup); s2a_rr_put(b, cap, &n, " 起点\n"); continue; }
        seen[ns] = st; who[ns++] = r;
        s2a_rr_put(b, cap, &n, " 起 "); s2a_rr_hex(b, cap, &n, st, 0); s2a_rr_put(b, cap, &n, "：");
        for (int i = 0; i < 8; i++) { if (i) s2a_rr_put(b, cap, &n, " "); s2a_rr_hex(b, cap, &n, q[i], 1); }
        s2a_rr_put(b, cap, &n, "\n");
    }
    return n;
}
#endif
