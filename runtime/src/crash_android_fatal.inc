// Android 致命信号处理器的 fatal 行与收尾（crash.c 的 __ANDROID__ 分支包含；宿主单测直接包含同一份实现）。
// fatal 行：addr / pc / sp、pc 所在模块偏移，再沿 ucontext x29 帧链逐层打调用方返回地址 + 模块偏移
//   （tombstone 常常只展开到 libc，fatal 行这层帧链是看到调用方的唯一线索）。
// 收尾：写完 fatal 行后，旧处置是处理器时在同一信号现场直接链回（套用其 sa_mask / SA_NODEFER），
//   不拆自己的处置——本库各信号处理器全程在位，收尾窗口里其他线程的缺页仍走本库认领。
//   无旧处置可链（缺省 / 忽略 / 未记录）时回落：恢复安装前的处置，同步故障返回重放、异步重投，
//   让系统 debuggerd 照常收 tombstone；不能再用 _exit 抢在系统前面退出。
// 全部是 async-signal-safe 调用（open / read / close / write / sigaction / sigprocmask / raise / _exit
//   / fcntl / process_vm_readv / vm_read_overwrite / socket / connect / writev / clock_gettime）；不分配内存。
// 现场（12-03）：fatal 行之后再打寄存器 / pc 附近指令字节 / pc 与故障地址所在段；三处同落（日志管道、red.log、logd 崩溃缓冲）。
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <signal.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <sys/ucontext.h>
#include <time.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/uio.h>            // writev（崩溃缓冲报文）；Linux 的 process_vm_readv 也在这里
#if defined(__APPLE__)
#include <mach/mach.h>          // vm_read_overwrite：帧记录经内核读，读不到只回 0、不二次缺页
#elif defined(__linux__)
#include <sys/syscall.h>
#include <sys/uio.h>            // process_vm_readv，同上
#endif

// ===== 帧链（#1555）与 /proc/self/maps 快照 =====
// maps 快照静态缓冲 = 「预先映射好的缓冲」：安装时（remember 首调）先垫一份，打 fatal 行时
//   再尽力刷新；open 失败沿用上一份，首次即失败 len 为 0 → 行只打 pc/sp，不崩。
//   handler 里照旧只碰这一个文件的一次 open/read（系统调用层、无锁、不开新文件），
//   之后模块解析 / 可读性核查全部变成对这份缓冲的纯内存扫描。
#define S2A_MAPS_CAP (512u * 1024u)   // 超出截断只丢尾部映射的解析，不崩（128 KiB 时安卓大进程常截断到 pc 段之后：无 mod=、链 broken@0）
static char s2a_maps_buf[S2A_MAPS_CAP];
static size_t s2a_maps_len;           // 0 = 拿不到快照：fatal 行退化为 addr / pc / sp
static int s2a_maps_frozen;           // 单测注入快照后置 1，refresh 不再覆盖（生产恒 0）
static int s2a_maps_trunc;            // 快照读满上限（后面还有行没进来）：段查找改走 s2a_maps_stream 逐地址流式补查（12-03：大款游戏起局 60 秒 maps 近 900 KB）
static const char *s2a_maps_path = "/proc/self/maps";   // 单测改指合成文件

static size_t s2a_maps_refresh(void) {
    if (s2a_maps_frozen) return s2a_maps_len;
    int fd = open(s2a_maps_path, O_RDONLY);
    if (fd < 0) return s2a_maps_len;
    size_t n = 0;
    while (n < sizeof s2a_maps_buf) {
        ssize_t r = read(fd, s2a_maps_buf + n, sizeof s2a_maps_buf - n);
        if (r <= 0) break;
        n += (size_t)r;
    }
    close(fd);
    if (n) { s2a_maps_len = n; s2a_maps_trunc = n == sizeof s2a_maps_buf; }
    return s2a_maps_len;
}

// 一行 maps「lo-hi perms off dev inode path」解析；到 off 为止字段齐才回 1，path 可空。
// fid = dev:inode+inode+path 的原文区间：两个段是否同一文件只做文本比对，不解析数字（#1365 映像合并用）。
typedef struct { uint64_t lo, hi, off; int rd; const char *path; size_t plen;
                 const char *fid; size_t fidlen; } s2a_seg_t;
static uint64_t s2a_hexp(const char **p, const char *e) {
    uint64_t v = 0;
    for (; *p < e && ((**p >= '0' && **p <= '9') || (**p >= 'a' && **p <= 'f')); ++*p)
        v = v * 16 + (uint64_t)(**p <= '9' ? **p - '0' : **p - 'a' + 10);
    return v;
}
static int s2a_maps_line(const char *s, const char *e, s2a_seg_t *g) {
    const char *p = s;
    g->lo = s2a_hexp(&p, e);
    if (p >= e || *p != '-') return 0;
    ++p;
    g->hi = s2a_hexp(&p, e);
    while (p < e && *p == ' ') ++p;
    if (e - p < 4) return 0;
    g->rd = (*p == 'r');
    p += 4;
    while (p < e && *p == ' ') ++p;
    g->off = s2a_hexp(&p, e);
    while (p < e && *p == ' ') ++p;
    g->fid = p;
    for (int f = 0; f < 2 && p < e; ++f) { while (p < e && *p != ' ') ++p; while (p < e && *p == ' ') ++p; }   // dev、inode
    g->fidlen = (size_t)(e - g->fid);
    g->path = p; g->plen = (size_t)(e - p);
    return 1;
}
// 找含 a 的段；maps 段本不重叠，取最后一个命中与旧流式扫描口径一致。
static int s2a_maps_find(const char *m, size_t len, uint64_t a, s2a_seg_t *g) {
    const char *p = m, *e = m + len;
    int hit = 0;
    while (p < e) {
        const char *nl = memchr(p, '\n', (size_t)(e - p)), *le = nl ? nl : e;
        s2a_seg_t t;
        if (s2a_maps_line(p, le, &t) && a >= t.lo && a < t.hi) { *g = t; hit = 1; }
        p = nl ? nl + 1 : e;
    }
    return hit;
}
// 帧记录整 16 字节落在同一可读段内才算可读（未映射 / 不可读 / 跨段都不算；hi - a 不绕回）
static int s2a_maps_readok(const char *m, size_t len, uint64_t a) {
    s2a_seg_t g;
    return s2a_maps_find(m, len, a, &g) && g.rd && g.hi - a >= 16;
}

// ELF 映像合并（#1365）：同一文件（fid 文本相同 = 同 dev:inode+路径）、VA 相接（上段 hi == 本段
//   lo）、file offset 连续（本段 off == 上段 off + 上段长度）的相邻 maps 段算同一映像——
//   NativeAOT InitGSCookie 把 .rodata 一页 mprotect 成 r--，同一个 base.apk 映像裂成
//   r-x|r--|r-x 三段；合并后模块偏移从映像首段起算，不因中间那页断开。
//   命中段所属映像的首段写进 *img；口径与 find 同（段不重叠、末命中生效）。
static int s2a_maps_image(const char *m, size_t len, uint64_t a, s2a_seg_t *img) {
    const char *p = m, *e = m + len;
    s2a_seg_t prev = {0, 0, 0, 0, NULL, 0, NULL, 0}, run = prev;
    int have = 0, hit = 0;
    while (p < e) {
        const char *nl = memchr(p, '\n', (size_t)(e - p)), *le = nl ? nl : e;
        s2a_seg_t t;
        if (s2a_maps_line(p, le, &t)) {
            if (!have || t.lo != prev.hi || t.off != prev.off + prev.hi - prev.lo ||
                t.fidlen != prev.fidlen || memcmp(t.fid, prev.fid, t.fidlen))
                run = t;   // 不相接 / 不同文件 / offset 断：本段另起映像
            if (a >= t.lo && a < t.hi) { *img = run; hit = 1; }
            prev = t; have = 1;
        } else have = 0;   // 解析不了的行断开映像，后面的段不能接回前一个
        p = nl ? nl + 1 : e;
    }
    return hit;
}

// 帧记录经内核读：maps 核查后的 munmap 竞争由内核兜住，读不到回 0，不会二次缺页。
static int s2a_fatal_pread(uint64_t a, uint64_t rec[2]) {
#if defined(__APPLE__)
    vm_size_t got = 0;
    return vm_read_overwrite(mach_task_self(), (vm_address_t)a, 16, (vm_address_t)rec, &got) == KERN_SUCCESS && got == 16;
#elif defined(__linux__)
    struct iovec l = {rec, 16}, r = {(void *)(uintptr_t)a, 16};
    return process_vm_readv(getpid(), &l, 1, &r, 1, 0) == 16;
#else
    (void)a; (void)rec; return 0;
#endif
}
// ucontext 取帧指针：aarch64 = x29，x86_64 = rbp；空 context / 其他架构回 0（不展开）。
static uint64_t s2a_fatal_ctx_fp(const void *context) {
    if (!context) return 0;
    const ucontext_t *u = context;
#if defined(__APPLE__) && defined(__aarch64__)
    return (uint64_t)u->uc_mcontext->__ss.__fp;
#elif defined(__APPLE__)
    return (uint64_t)u->uc_mcontext->__ss.__rbp;
#elif defined(__aarch64__)
    return (uint64_t)u->uc_mcontext.regs[29];
#elif defined(__x86_64__) && defined(REG_RBP)
    return (uint64_t)u->uc_mcontext.gregs[REG_RBP];
#else
    (void)u; return 0;
#endif
}

// ===== 快照截断时的逐地址流式补查（12-03） =====
// 重新顺序读一遍 maps（4 KB 滚动缓冲，跨块的半行接上），逐行解析；按 s2a_maps_image 同一合并规则跟踪映像首段。
//   命中 a 所在段即停：记该行原文、段属性与映像首段（路径 / fid 拷进结构体，不指回缓冲）。只用 open / read / close。
typedef struct { int hit; uint64_t lo, hi; int rd; char line[224]; size_t ln;
                 uint64_t img_lo, img_off; char img_path[192]; size_t img_pl; } s2a_mstream_t;
static void s2a_cpy(char *d, size_t cap, size_t *dn, const char *s, size_t n) { if (n >= cap) n = cap - 1; memcpy(d, s, n); d[n] = 0; *dn = n; }
static int s2a_maps_stream(uint64_t a, s2a_mstream_t *r) {
    r->hit = 0;
    int fd = open(s2a_maps_path, O_RDONLY);
    if (fd < 0) return 0;
    static char buf[4096], line[512];   // 静态：信号栈上不占 4.5 KB（两线程同时致命只损模块名）
    size_t ln = 0; int have = 0, over = 0;
    uint64_t p_hi = 0, p_off = 0, p_lo = 0; char p_fid[256]; size_t p_fn = 0;
    uint64_t run_lo = 0, run_off = 0; char run_path[192]; size_t run_pl = 0;
    for (;;) {
        ssize_t k = read(fd, buf, sizeof buf);
        if (k <= 0) break;
        for (ssize_t i = 0; i < k && !r->hit; ++i) {
            if (buf[i] != '\n') { if (ln < sizeof line) line[ln++] = buf[i]; else over = 1; continue; }
            s2a_seg_t t;
            if (!over && s2a_maps_line(line, line + ln, &t)) {
                if (!have || t.lo != p_hi || t.off != p_off + p_hi - p_lo || t.fidlen != p_fn || memcmp(t.fid, p_fid, t.fidlen)) {
                    run_lo = t.lo; run_off = t.off; s2a_cpy(run_path, sizeof run_path, &run_pl, t.path, t.plen);
                }
                if (a >= t.lo && a < t.hi) {
                    r->hit = 1; r->lo = t.lo; r->hi = t.hi; r->rd = t.rd;
                    s2a_cpy(r->line, sizeof r->line, &r->ln, line, ln);
                    r->img_lo = run_lo; r->img_off = run_off; memcpy(r->img_path, run_path, run_pl + 1); r->img_pl = run_pl;
                }
                p_lo = t.lo; p_hi = t.hi; p_off = t.off; s2a_cpy(p_fid, sizeof p_fid, &p_fn, t.fid, t.fidlen); have = 1;
            } else have = 0;
            ln = 0; over = 0;
        }
        if (r->hit) break;
    }
    close(fd);
    return r->hit;
}
// 段查找统一口：快照完整走快照；快照截断走流式补查，结果拷进 st，g 的指针指向 st
static int s2a_find_image(const char *maps, size_t mlen, uint64_t a, s2a_seg_t *g, s2a_mstream_t *st) {
    if (!s2a_maps_trunc) return s2a_maps_image(maps, mlen, a, g);
    if (!s2a_maps_stream(a, st)) return 0;
    memset(g, 0, sizeof *g);
    g->lo = st->img_lo; g->off = st->img_off; g->path = st->img_path; g->plen = st->img_pl; g->rd = st->rd;
    return 1;
}

// 行缓冲有界拼接：超长只截断不越界（snprintf 不在 async-signal-safe 清单，照手写）。
typedef struct { char *b; size_t n, cap; } s2a_w_t;
static void s2a_w_ch(s2a_w_t *w, char c) { if (w->n + 1 < w->cap) w->b[w->n++] = c; }
static void s2a_w_raw(s2a_w_t *w, const char *s) { for (; *s; ++s) s2a_w_ch(w, *s); }
static void s2a_w_mem(s2a_w_t *w, const char *s, size_t n) { for (size_t i = 0; i < n; ++i) s2a_w_ch(w, s[i]); }
static void s2a_w_hex(s2a_w_t *w, uint64_t v) {
    static const char h[] = "0123456789abcdef";
    for (int s = 60; s >= 0; s -= 4) s2a_w_ch(w, h[(v >> s) & 15]);
}
static void s2a_w_dec(s2a_w_t *w, unsigned v) {
    char t[12]; int n = 0;
    do { t[n++] = (char)('0' + v % 10); v /= 10; } while (v && n < (int)sizeof t);
    while (n) s2a_w_ch(w, t[--n]);
}
// 「模块名+库内偏移」：path 字段取最后 '/' 之后做模块名（addr2line -e lib.so 可直接用）。
//   img = a 所在 ELF 映像的首段（s2a_maps_image）：偏移 = a - 首段 lo + (首段 off - 库在容器内
//   的 data offset)。容器内嵌库（base.apk!/lib/… 这类 '!' 路径）的 data offset = 映像首段
//   off（首段恰是库在容器文件里的第一页）；独立 .so 的容器就是它自己、offset 为 0（不减）。
static void s2a_w_mod(s2a_w_t *w, const s2a_seg_t *img, uint64_t a) {
    const char *b = img->path; size_t bn = img->plen;
    int embedded = 0;
    for (size_t i = 0; i < img->plen; ++i) {
        if (img->path[i] == '/') { b = img->path + i + 1; bn = img->plen - i - 1; }
        if (img->path[i] == '!') embedded = 1;
    }
    s2a_w_mem(w, b, bn); s2a_w_ch(w, '+');
    s2a_w_hex(w, a - img->lo + img->off - (embedded ? img->off : 0));
}

// 安装顺序与 crash.c 的 android_install 共用这一份；s2a_android_fatal_remember 按同一顺序存原处置。
static const int s2a_android_fatal_signals[] = {SIGSEGV, SIGBUS, SIGILL, SIGTRAP, SIGFPE, SIGABRT};
#define S2A_ANDROID_FATAL_SIGNAL_COUNT (sizeof s2a_android_fatal_signals / sizeof *s2a_android_fatal_signals)
static struct sigaction s2a_android_fatal_previous[S2A_ANDROID_FATAL_SIGNAL_COUNT];
static int s2a_android_fatal_previous_valid[S2A_ANDROID_FATAL_SIGNAL_COUNT];

static int s2a_android_fatal_index(int sig) {
    for (size_t i = 0; i < S2A_ANDROID_FATAL_SIGNAL_COUNT; ++i)
        if (s2a_android_fatal_signals[i] == sig) return (int)i;
    return -1;
}

// 装自己的处理器之前记下原处置：系统先装的 debuggerd handler 在重放 / 重投时优先链回。
// fn = 本库处理器：若原处置已经是它（先装本库处理器再 remember），视为无效并回落 SIG_DFL，
//   否则恢复后重放会再次进本处理器、无限自环。不能用「非本库地址」判断——NativeAOT 静态链进同一个 .so。
static void s2a_android_fatal_remember(int sig, void (*fn)(int, siginfo_t *, void *)) {
    static int maps_warmed;
    if (!maps_warmed) { maps_warmed = 1; (void)s2a_maps_refresh(); }   // 安装期垫一份快照：崩溃时 open 失败仍有旧表
    int index = s2a_android_fatal_index(sig);
    if (index < 0) return;
    struct sigaction old;
    if (sigaction(sig, NULL, &old) == 0 && old.sa_sigaction != fn) {
        s2a_android_fatal_previous[index] = old;
        s2a_android_fatal_previous_valid[index] = 1;
    }
}

static int s2a_android_fatal_is_handler(const struct sigaction *sa) {
    return sa->sa_handler != SIG_DFL && sa->sa_handler != SIG_IGN;
}

// 同步故障（内核给的 si_code > 0）返回后指令重放；kill / raise / tgkill（si_code <= 0）
// 与 MTE 异步报告（SEGV_MTEAERR）不会重放，必须按原 siginfo 重投，否则进程打完 fatal 行继续跑。
static int s2a_android_fatal_replayable(const siginfo_t *si) {
#if defined(__APPLE__)
    // Darwin 的 si_code 不区分 kill 投递的 SIGSEGV（kill 也是 SEGV_ACCERR），宿主单测一律走重投；
    // 生产路径是 Android，下面按 si_code 区分同步 / 异步。
    (void)si;
    return 0;
#else
    if (!si || si->si_code <= 0) return 0;
#ifdef SEGV_MTEAERR
    if (si->si_code == SEGV_MTEAERR) return 0;
#endif
    return 1;
#endif
}

// 原样重投（bionic debuggerd resend_signal 同法）：保留 si_code / si_pid / si_value；
// 失败再 raise；都失败交回调用方 _exit。正常不返回。
static void s2a_android_fatal_resend(int sig, const siginfo_t *si) {
#if defined(__linux__) && defined(SYS_rt_tgsigqueueinfo)
    long tid = syscall(SYS_gettid);
    if (tid > 0 && syscall(SYS_rt_tgsigqueueinfo, getpid(), (pid_t)tid, sig, (siginfo_t *)si) == 0) return;
#else
    (void)si;
#endif
    (void)raise(sig);
}

// 恢复安装前的处置并解除阻塞。返回 1 = 同步故障，调用方返回后指令重放；
// 返回 0 = 已重投（正常不返回；返回则调用方 _exit(128 + sig) 兜底）。
static int s2a_android_fatal_restore(int sig, const siginfo_t *si) {
    struct sigaction dfl;
    memset(&dfl, 0, sizeof dfl);
    dfl.sa_handler = SIG_DFL;
    sigemptyset(&dfl.sa_mask);
    int index = s2a_android_fatal_index(sig);
    const struct sigaction *action = &dfl;
    if (index >= 0 && s2a_android_fatal_previous_valid[index] &&
        s2a_android_fatal_is_handler(&s2a_android_fatal_previous[index]))
        action = &s2a_android_fatal_previous[index];
    if (sigaction(sig, action, NULL) != 0) return 0;   // 恢复不了就交回调用方 _exit 兜底，不能返回重放成死循环
    sigset_t unblock;
    sigemptyset(&unblock);
    sigaddset(&unblock, sig);
    if (sigprocmask(SIG_UNBLOCK, &unblock, NULL) != 0) return 0;
    if (s2a_android_fatal_replayable(si)) return 1;
    s2a_android_fatal_resend(sig, si);
    return 0;
}

// fatal 行本体：addr / pc / sp 必打；maps 快照拿到才打 mod 与帧链，拿不到只留 pc/sp、不崩。
//   dladdr 有 linker 锁、信号处理器里可能死锁，模块解析照旧靠 /proc/self/maps——
//   现由调用方先快照进 s2a_maps_buf，这里只对快照纯内存扫描，不开新文件、不分配。
// 帧链：从 ucontext x29 起至多 S2A_FATAL_CHAIN_MAX 层，每层打返回地址 + 所在模块偏移。
//   每层先核 fp 16 字节对齐、严格递增（防环路 / 栈翻转）、[fp,fp+16) 全落某可读段，
//   再经内核读帧记录（核查后的 munmap 竞争由内核兜底）；任一不满足即停并标
//   chain=broken@K（K = 已打层数）。fp 为 0 / 读到返回地址为 0 算自然到顶，不标。
// 现场注记（#2464：高通驱动在 vkCreateGraphicsPipelines 里编着色器时空指针崩，致命行只有驱动内偏移，看不出是哪条管线）：
//   线程在做「可能崩在别人代码里」的事之前记一句（后端建管线前记各阶段程序键），做完清掉；致命行若出自同一线程，行尾带 doing=。
//   按线程占槽，信号处理里只读内存、不拿锁不分配；槽满就不记（只少一句注记，不影响别的）。线程退出不还槽：记注记的线程是固定的几条建管线线程。
#define S2A_FATAL_NOTE_SLOTS 16
#define S2A_FATAL_NOTE_LEN 160
static struct { _Atomic uintptr_t owner; char text[S2A_FATAL_NOTE_LEN]; const void *blob; size_t blob_n; } g_fatal_note[S2A_FATAL_NOTE_SLOTS];
static uintptr_t s2a_fatal_note_self(void) { return (uintptr_t)pthread_self(); }
void s2a_fatal_note(const char *text) {
    const uintptr_t me = s2a_fatal_note_self();
    int slot = -1;
    for (int i = 0; i < S2A_FATAL_NOTE_SLOTS && slot < 0; ++i)
        if (atomic_load_explicit(&g_fatal_note[i].owner, memory_order_relaxed) == me) slot = i;
    for (int i = 0; i < S2A_FATAL_NOTE_SLOTS && slot < 0 && text; ++i) {
        uintptr_t free_slot = 0;
        if (atomic_compare_exchange_strong(&g_fatal_note[i].owner, &free_slot, me)) slot = i;
    }
    if (slot < 0) return;
    char *t = g_fatal_note[slot].text;
    g_fatal_note[slot].blob = NULL; g_fatal_note[slot].blob_n = 0;   // 新注记 / 清注记都先摘掉旧附件（附件只属于它挂上时的那件事）
    if (!text) { t[0] = 0; return; }
    size_t n = strlen(text);
    if (n >= S2A_FATAL_NOTE_LEN) n = S2A_FATAL_NOTE_LEN - 1;
    memcpy(t, text, n); t[n] = 0;
}
// 最近绑定的管线环：环本体与格式化在 fatal_pipe_ring.inc（安卓 / 鸿蒙 / 苹果共用一份），这里只把它接到致命行尾
#include "fatal_pipe_ring.inc"
static void s2a_fatal_pipe_write(s2a_w_t *w) {
    char r[S2A_FATAL_PIPE_TEXT];
    s2a_w_mem(w, r, s2a_fatal_pipe_recent(r, sizeof r));
}
static const char *s2a_fatal_note_mine(void) {
    const uintptr_t me = s2a_fatal_note_self();
    for (int i = 0; i < S2A_FATAL_NOTE_SLOTS; ++i)
        if (atomic_load_explicit(&g_fatal_note[i].owner, memory_order_relaxed) == me && g_fatal_note[i].text[0]) return g_fatal_note[i].text;
    return NULL;
}
// 注记附件（Mali 族 doing=cpipe：r44p1 驱动在 vkCreateComputePipelines 里读空指针，每次是不同的计算着色器、我们手上没有 Mali 机）：
//   记注记之后挂上本次交给驱动的 SPIR-V（调用方保证到清注记前有效，不拷贝）；本线程致命时跟在致命行后按十六进制分行写进会话日志，
//   玩家诊断包里就有那条着色器、离机能 spirv-val / 逐条对照。只写会话日志（g_s2a_logfd）：red.log 与 logd 崩溃缓冲只收致命行本身。
//   取回：grep 'fatal spv cs=<键>' 会话日志 | 按 i/n 排好取末列 | xxd -r -p > cs.spv
void s2a_fatal_note_blob(const void *p, size_t n) {
    const uintptr_t me = s2a_fatal_note_self();
    for (int i = 0; i < S2A_FATAL_NOTE_SLOTS; ++i)
        if (atomic_load_explicit(&g_fatal_note[i].owner, memory_order_relaxed) == me) {
            if (!g_fatal_note[i].text[0]) return;   // 没有注记就没有可挂的事
            g_fatal_note[i].blob = p; g_fatal_note[i].blob_n = p ? n : 0;
            return;
        }
}
#define S2A_FATAL_SPV_ROW 1024u                 // 每行原始字节数（十六进制 2 KB，远低于各日志行上限）
#define S2A_FATAL_SPV_MAX (512u * 1024u)        // 超过只写前这么多（Mali 族已见的计算着色器都在几十 KB）
static void s2a_fatal_blob_write(const char *note) {
    const uintptr_t me = s2a_fatal_note_self();
    const unsigned char *b = NULL; size_t n = 0;
    for (int i = 0; i < S2A_FATAL_NOTE_SLOTS && !b; ++i)
        if (atomic_load_explicit(&g_fatal_note[i].owner, memory_order_relaxed) == me && g_fatal_note[i].text[0]) {
            b = g_fatal_note[i].blob; n = g_fatal_note[i].blob_n;
        }
    if (!b || !n) return;
    const size_t total = n;
    if (n > S2A_FATAL_SPV_MAX) n = S2A_FATAL_SPV_MAX;
    const char *key = strstr(note, " cs=");   // 只取计算阶段键作标签（注记形如「cpipe cs=…」）
    const unsigned rows = (unsigned)((n + S2A_FATAL_SPV_ROW - 1) / S2A_FATAL_SPV_ROW);
    static char line[2 * S2A_FATAL_SPV_ROW + 160];   // 静态：信号栈上不占 2 KB（两线程同时致命只损这几行）
    static const char h[] = "0123456789abcdef";
    for (unsigned r = 0; r < rows; ++r) {
        s2a_w_t w = {line, 0, sizeof line};
        s2a_w_raw(&w, "[s2a] fatal spv");
        if (key) { const char *e = key + 4; while (*e && *e != ' ') ++e; s2a_w_mem(&w, key, (size_t)(e - key)); }
        s2a_w_raw(&w, " bytes="); s2a_w_dec(&w, (unsigned)total);
        s2a_w_ch(&w, ' '); s2a_w_dec(&w, r + 1); s2a_w_ch(&w, '/'); s2a_w_dec(&w, rows); s2a_w_ch(&w, ' ');
        const size_t lo = (size_t)r * S2A_FATAL_SPV_ROW, hi = lo + S2A_FATAL_SPV_ROW < n ? lo + S2A_FATAL_SPV_ROW : n;
        for (size_t k = lo; k < hi; ++k) { s2a_w_ch(&w, h[b[k] >> 4]); s2a_w_ch(&w, h[b[k] & 15]); }
        s2a_w_ch(&w, '\n');
        ssize_t ignored = write(g_s2a_logfd, line, w.n); (void)ignored;
    }
}

// ===== 现场落三处：日志管道 / red.log / logd 崩溃缓冲（12-03） =====
// 进程交给系统后很快就死：日志管道里的行要靠转发线程送进 logcat，常来不及（DQ11S 崩局 logcat 里一行都没有）；
//   red.log 在应用私有目录，正式包取不到。所以再照 bionic async_safe 的做法，直接往 logd 写入口
//   （/dev/socket/logdw）发报文，进 crash 缓冲——和系统墓碑同处，脚本存的 `logcat -b crash` 自动带上。
// 只用 socket / fcntl / connect / writev / close / clock_gettime / syscall(gettid)，async-signal-safe、不分配。
static const char *s2a_logdw_path = "/dev/socket/logdw";   // 单测改指临时 socket
#define S2A_LOGD_CRASH 4u            // logd 的 LOG_ID_CRASH
#define S2A_LOGD_FATAL 7u            // ANDROID_LOG_FATAL
static size_t s2a_logd_chunk = 4000;   // 单条报文正文上限（logd 收 4068），长行切段；单测调小（macOS 本地 dgram 单条只收 2 KB）
static int s2a_crashlog_open(void) {
    int fd = socket(AF_UNIX, SOCK_DGRAM, 0);
    if (fd < 0) return -1;
    (void)fcntl(fd, F_SETFD, FD_CLOEXEC);
    int fl = fcntl(fd, F_GETFL);
    if (fl >= 0) (void)fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    struct sockaddr_un a; memset(&a, 0, sizeof a);
    a.sun_family = AF_UNIX;
    size_t pl = strlen(s2a_logdw_path);
    if (pl >= sizeof a.sun_path) { close(fd); return -1; }
    memcpy(a.sun_path, s2a_logdw_path, pl);
    if (connect(fd, (const struct sockaddr *)&a, sizeof a) != 0) { close(fd); return -1; }
    return fd;
}
// 按行发；每行一条报文（头：日志号 1 + 线程号 2 + 秒 4 + 纳秒 4，紧排 11 字节；正文：优先级 1 + "S2Arm\0" + 行 + "\0"）
static void s2a_crashlog(const char *msg, size_t n) {
    int fd = s2a_crashlog_open();
    if (fd < 0) return;
    struct timespec ts = {0, 0};
    (void)clock_gettime(CLOCK_REALTIME, &ts);
#if defined(__linux__)
    uint16_t tid = (uint16_t)syscall(SYS_gettid);
#else
    uint16_t tid = 0;
#endif
    uint8_t hdr[11];
    uint32_t sec = (uint32_t)ts.tv_sec, nsec = (uint32_t)ts.tv_nsec;
    hdr[0] = (uint8_t)S2A_LOGD_CRASH;
    memcpy(hdr + 1, &tid, 2); memcpy(hdr + 3, &sec, 4); memcpy(hdr + 7, &nsec, 4);
    static const uint8_t prio = S2A_LOGD_FATAL;
    static const char tag[] = "S2Arm", nul = 0;
    const char *p = msg, *e = msg + n;
    while (p < e) {
        const char *nl = memchr(p, '\n', (size_t)(e - p)), *le = nl ? nl : e;
        for (const char *q = p; q < le; ) {
            size_t k = (size_t)(le - q) > s2a_logd_chunk ? s2a_logd_chunk : (size_t)(le - q);
            struct iovec v[5] = {{hdr, sizeof hdr}, {(void *)&prio, 1}, {(void *)tag, sizeof tag}, {(void *)q, k}, {(void *)&nul, 1}};
            ssize_t ignored = writev(fd, v, 5); (void)ignored;
            q += k;
        }
        p = nl ? nl + 1 : e;
    }
    close(fd);
}
static void s2a_fatal_emit(const char *message, size_t n) {
    int flags = fcntl(g_s2a_logfd, F_GETFL);
    if (flags >= 0 && !fcntl(g_s2a_logfd, F_SETFL, flags | O_NONBLOCK)) {
        ssize_t ignored = write(g_s2a_logfd, message, n); (void)ignored;
    }
    // 同一行再落 red.log：脚本/无 root 取证优先读 red.log；实现只 open/write/fsync，
    // 与 fatal 行同一异步信号安全口径。
    // 只在 __ANDROID__ 下引用：red.log 是安卓侧文件（android/native/redlog.c 提供）；
    // 宿主 / 原生单测（make native-test-*，单个 .c 直接链）没有这个实现，若在 macOS 上留下未定义
    // 弱引用，ld64 会拒绝链接（ELF 允许，所以 Linux 单测看不出来）。Android 内部保持弱符号：
    // engine=OFF / 诊断目标没链 redlog.c 时自然跳过。
#if defined(__ANDROID__)
    {
        extern void s2a_android_redlog_write(const char *, size_t) __attribute__((weak));
        if (s2a_android_redlog_write) s2a_android_redlog_write(message, n);
    }
    s2a_crashlog(message, n);
#endif
}

// ===== 现场行（12-03）：栈坏（返回地址被破坏、帧链断）时 fatal 行只剩 pc / sp，定因靠这几行 =====
// regs = 全部通用寄存器 + fp / lr / sp / pc / pstate；code = pc 前 32 字节起 64 字节指令（经内核读，读不到写 ??）；
// seg pc / seg addr = 两个地址所在 maps 原行（不在任何段写「未映射」）。
static void s2a_w_maps_raw(s2a_w_t *w, const char *m, size_t len, uint64_t a) {
    if (s2a_maps_trunc) {   // 快照截断：流式补查，行尾标出处
        static s2a_mstream_t st;
        if (s2a_maps_stream(a, &st)) { s2a_w_mem(w, st.line, st.ln); s2a_w_raw(w, "（流式补查）"); }
        else s2a_w_raw(w, "未映射（流式补查）");
        return;
    }
    const char *p = m, *e = m + len, *hs = NULL; size_t hn = 0;
    while (p < e) {
        const char *nl = memchr(p, '\n', (size_t)(e - p)), *le = nl ? nl : e;
        s2a_seg_t t;
        if (s2a_maps_line(p, le, &t) && a >= t.lo && a < t.hi) { hs = p; hn = (size_t)(le - p); }
        p = nl ? nl + 1 : e;
    }
    if (hs) s2a_w_mem(w, hs, hn); else s2a_w_raw(w, len ? "未映射" : "maps 不可得");
}
static size_t s2a_android_fatal_scene(char *out, size_t cap, const void *context, uint64_t addr, uint64_t pc,
                                      const char *maps, size_t mlen) {
    s2a_w_t w = {out, 0, cap};
    if (context) {
        const ucontext_t *u = context;
        uint64_t x[29], fp = 0, lr = 0, sp = 0, cpc = 0, pst = 0; int have = 1;
#if defined(__APPLE__) && defined(__aarch64__)
        for (int i = 0; i < 29; ++i) x[i] = u->uc_mcontext->__ss.__x[i];
        fp = u->uc_mcontext->__ss.__fp; lr = u->uc_mcontext->__ss.__lr; sp = u->uc_mcontext->__ss.__sp;
        cpc = u->uc_mcontext->__ss.__pc; pst = u->uc_mcontext->__ss.__cpsr;
#elif defined(__linux__) && defined(__aarch64__)
        for (int i = 0; i < 29; ++i) x[i] = u->uc_mcontext.regs[i];
        fp = u->uc_mcontext.regs[29]; lr = u->uc_mcontext.regs[30]; sp = u->uc_mcontext.sp;
        cpc = u->uc_mcontext.pc; pst = u->uc_mcontext.pstate;
#elif defined(__linux__) && defined(__x86_64__)
        cpc = (uint64_t)u->uc_mcontext.gregs[REG_RIP]; have = 0;   // 寄存器行只按 arm64 格式打；指令与段仍取现场 pc
#else
        (void)u; have = 0;
#endif
        if (have) {
            s2a_w_raw(&w, "[s2a] fatal regs");
            for (unsigned i = 0; i < 29; ++i) { s2a_w_raw(&w, " x"); s2a_w_dec(&w, i); s2a_w_ch(&w, '='); s2a_w_hex(&w, x[i]); }
            const uint64_t v[] = {fp, lr, sp, cpc, pst};
            const char *l[] = {" fp=", " lr=", " sp=", " pc=", " pst="};
            for (unsigned i = 0; i < 5; ++i) { s2a_w_raw(&w, l[i]); s2a_w_hex(&w, v[i]); }
            s2a_w_ch(&w, '\n');
        }
        if (cpc) pc = cpc;   // 指令与段以现场 pc 为准（调用方传的 pc 可能为 0）
    }
    static const char h[] = "0123456789abcdef";
    uint64_t base = (pc >= 32 ? pc - 32 : 0) & ~3ull;
    s2a_w_raw(&w, "[s2a] fatal code@"); s2a_w_hex(&w, base); s2a_w_ch(&w, ':');
    for (unsigned k = 0; k < 4; ++k) {
        uint64_t rec[2]; int ok = s2a_fatal_pread(base + 16u * k, rec);
        const uint8_t *b = (const uint8_t *)rec;
        for (unsigned i = 0; i < 16; ++i) {
            if (!(i & 3)) s2a_w_ch(&w, ' ');
            if (base + 16u * k + i == pc) s2a_w_ch(&w, '>');
            s2a_w_ch(&w, ok ? h[b[i] >> 4] : '?'); s2a_w_ch(&w, ok ? h[b[i] & 15] : '?');
        }
    }
    s2a_w_ch(&w, '\n');
    s2a_w_raw(&w, "[s2a] fatal seg pc: "); s2a_w_maps_raw(&w, maps, mlen, pc); s2a_w_ch(&w, '\n');
    s2a_w_raw(&w, "[s2a] fatal seg addr: "); s2a_w_maps_raw(&w, maps, mlen, addr); s2a_w_ch(&w, '\n');
    return w.n;
}

#define S2A_FATAL_CHAIN_MAX 16u   // 帧链层数上限（owner 定 16）
static void s2a_android_fatal_line(int sig, uintptr_t addr, uintptr_t pc, uintptr_t sp, int chained,
                                   uint64_t fp, const char *maps, size_t mlen) {
    char message[4096];   // 16 层帧 + 模块名最坏 ~2.3 KB；s2a_w_* 有界拼接兜底，超长只截断
    s2a_w_t w = {message, 0, sizeof message};
    s2a_w_raw(&w, "[s2a] Android fatal signal ");
    s2a_w_ch(&w, (char)('0' + sig / 10)); s2a_w_ch(&w, (char)('0' + sig % 10));
    const uint64_t values[] = {(uint64_t)addr, (uint64_t)pc, (uint64_t)sp};
    const char *labels[] = {" addr=", " pc=", " sp="};
    for (unsigned i = 0; i < 3; ++i) { s2a_w_raw(&w, labels[i]); s2a_w_hex(&w, values[i]); }
    if (mlen) {
        s2a_seg_t g;
        static s2a_mstream_t st;   // 处理器里不分配；同时两线程致命只损模块名
        if (s2a_maps_trunc) s2a_w_raw(&w, " maps=截断");
        if (s2a_find_image(maps, mlen, (uint64_t)pc, &g, &st) && g.plen) { s2a_w_raw(&w, " mod="); s2a_w_mod(&w, &g, (uint64_t)pc); }
        uint64_t prev = 0, rec[2];
        unsigned k = 0; int broke = 0;
        while (fp && k < S2A_FATAL_CHAIN_MAX) {
            // 快照截断时栈段多半不在快照里：只靠内核读（读不到回 0、不二次缺页）判可读
            if ((fp & 15) || fp <= prev || (!s2a_maps_trunc && !s2a_maps_readok(maps, mlen, fp)) || !s2a_fatal_pread(fp, rec)) { broke = 1; break; }
            if (!rec[1]) break;
            s2a_w_raw(&w, " f"); s2a_w_dec(&w, k); s2a_w_ch(&w, '='); s2a_w_hex(&w, rec[1]);
            if (s2a_find_image(maps, mlen, rec[1], &g, &st) && g.plen) { s2a_w_ch(&w, '/'); s2a_w_mod(&w, &g, rec[1]); }
            prev = fp; fp = rec[0]; ++k;
        }
        if (broke) { s2a_w_raw(&w, " chain=broken@"); s2a_w_dec(&w, k); }
    }
    const char *note = s2a_fatal_note_mine();
    if (note) { s2a_w_raw(&w, " doing="); s2a_w_raw(&w, note); }
    s2a_fatal_pipe_write(&w);
    // 行尾标 chained = 本次将链回旧处置（旧处置可能「认领」返回让进程续跑；不标的是恢复重放路径）。
    if (chained) s2a_w_raw(&w, " chained");
    s2a_w_ch(&w, '\n');
    s2a_fatal_emit(message, w.n);
    if (note) s2a_fatal_blob_write(note);   // 附件在致命行之后：致命行先落盘，附件写不完也不丢现场
    // #1504 诊断环（默认关；开了才有输出）：放在 fatal 行写出之后——环用 snprintf / nvn_plat_log，不是信号安全的，
    //   万一卡在日志锁上，fatal 行也已经落盘
    //   只在安卓 / 鸿蒙下引用（同上面 s2a_android_redlog_write）：实现在 Vulkan 后端 android/native/nvn/backend_vulkan.c，
    //   宿主单测（make native-test-crash_android_fatal，单个 .c 直接链）没有它，macOS ld64 拒绝未定义弱引用
#if defined(__ANDROID__) || defined(__OHOS__)
    { void s2a_vk_desc_ring_dump(void) __attribute__((weak)); if (s2a_vk_desc_ring_dump) s2a_vk_desc_ring_dump(); }
#endif
}

// 可链回 = 装库前记下的旧处置是有效处理器且有现场（context）可传。
static const struct sigaction *s2a_android_fatal_chainable(int sig, const void *context) {
    int index = s2a_android_fatal_index(sig);
    if (index < 0 || !s2a_android_fatal_previous_valid[index] || !context) return NULL;
    const struct sigaction *old = &s2a_android_fatal_previous[index];
    return s2a_android_fatal_is_handler(old) ? old : NULL;
}

// 旧处置是处理器时在同一信号现场直接链回，不拆自己的处置：NativeAOT / 系统 debuggerd 照常接棒，
//   收尾窗口里其他线程的例行写跟踪缺页仍走本库认领，不再落 debuggerd 顶罪（11-05 BotW qbotw8e：
//   原先恢复处置再重放，恢复瞬间起各信号的 s2a 处理器全部缺席，21255 NRE 走 fatal 后 nx-109 顶罪）。
// 调用前按内核投递语义补掩码：阻塞 old->sa_mask，未置 SA_NODEFER 再加本信号；处理器正常返回后还原。
//   debuggerd 注册时是全掩码，不补会让 GC 挂起 / 调试信号压在它上面。处理器 siglongjmp 离开时
//   掩码由它自己恢复（同内核投递），与这里无关。
// 返回语义：处理器返回 = POSIX 的「已处理重放」，调用方返回后出错指令重放。
//   - NativeAOT 认领受管故障（NRE 转换）：改写 ucontext 或 siglongjmp 回托管，进程续跑；
//   - bionic debuggerd：记 tombstone 后 signal(SIG_DFL) 并重投给本线程，然后返回——重放按
//     新处置即死、归因仍在真线程；它若先返回再被重投信号杀死，死因同样是本线程本信号；
//   残留窗口：链回的处理器若返回前用 sigaction 换掉本信号当前处置（debuggerd 的 SIG_DFL、
//   NativeAOT 恢复它自己的上一层），本信号自此脱离本库处置，换层后其他线程的同信号缺页
//   仍可能绕过认领——比原先「恢复瞬间起全信号裸奔到收局」窄得多，修不掉的记为限制。
static void s2a_android_fatal_chain(int sig, const struct sigaction *old,
                                    const siginfo_t *si, void *context) {
    sigset_t block = old->sa_mask, saved;
    if (!(old->sa_flags & SA_NODEFER)) sigaddset(&block, sig);
    sigprocmask(SIG_BLOCK, &block, &saved);
    if (old->sa_flags & SA_SIGINFO) old->sa_sigaction(sig, (siginfo_t *)si, context);
    else old->sa_handler(sig);
    sigprocmask(SIG_SETMASK, &saved, NULL);
}

// 刷屏只压「与上一行完全相同 (sig, addr, pc)」的重复——那才是自环形态（链回返回后指令重放、
//   同一处再缺页）。不能用全局行数预算：s2a 不认领的受管 NRE 也都走这里，N 次被认领的 NRE
//   会把预算耗光，之后的真 fatal 反而没行。无锁读写三个字段：并发真故障最坏多打一行或
//   漏压一行，不影响处置语义。压制只省日志，链回 / 恢复照常走。
static int s2a_android_fatal_dup(int sig, uintptr_t addr, uintptr_t pc) {
    static int last_sig;
    static uintptr_t last_addr, last_pc;
    if (last_sig == sig && last_addr == addr && last_pc == pc) return 1;
    last_sig = sig; last_addr = addr; last_pc = pc;
    return 0;
}

// ===== 崩溃时寄存器指向的原始内存（reg_raw.inc，三端共用；12-10）=====
// 读前先查映射表：整 0x40 字节落在同一个可读段才读（快照完整查快照，快照截断走流式补查；一份映射表都拿不到就不读），
//   再经内核读（s2a_fatal_pread 同口径）。游戏模块里的地址由 crash.c 装处理器时给的 s2a_fatal_in_module 排除；只编本文件的单测为空
#include "reg_raw.inc"
static int (*s2a_fatal_in_module)(uint64_t);
// 只在 pc 落在游戏模块里时打（同一个判定）：致命处理器也接 NativeAOT 受管空引用（旧处置认领后进程续跑），那条路上每次多读多写
//   几 KB 会拖慢恢复（真机 t_crash_android_fatal ⑦ 转换链 3 秒内只走完 2 次），而且这段本来就是给游戏野指针看的
static int (*s2a_fatal_guest_pc)(uint64_t);
static int s2a_rr_maps_ok(uint64_t a, size_t n) {
    if (!s2a_maps_len) return 0;
    if (s2a_maps_trunc) { static s2a_mstream_t st; return s2a_maps_stream(a, &st) && st.rd && st.hi - a >= n; }
    s2a_seg_t g; return s2a_maps_find(s2a_maps_buf, s2a_maps_len, a, &g) && g.rd && g.hi - a >= n;
}
static int s2a_rr_kread(uint64_t a, void *out, size_t n) {
#if defined(__APPLE__)
    vm_size_t got = 0;
    return vm_read_overwrite(mach_task_self(), (vm_address_t)a, (vm_size_t)n, (vm_address_t)out, &got) == KERN_SUCCESS && got == n;
#elif defined(__linux__)
    struct iovec l = {out, n}, r = {(void *)(uintptr_t)a, n};
    return process_vm_readv(getpid(), &l, 1, &r, 1, 0) == (ssize_t)n;
#else
    (void)a; (void)out; (void)n; return 0;
#endif
}
static size_t s2a_android_reg_raw(char *out, size_t cap, const void *context) {
    if (!context) return 0;
    const ucontext_t *u = context; uint64_t x[29], sp, pc;
#if defined(__APPLE__) && defined(__aarch64__)
    for (int i = 0; i < 29; ++i) x[i] = u->uc_mcontext->__ss.__x[i];
    sp = u->uc_mcontext->__ss.__sp; pc = u->uc_mcontext->__ss.__pc;
#elif defined(__linux__) && defined(__aarch64__)
    for (int i = 0; i < 29; ++i) x[i] = u->uc_mcontext.regs[i];
    sp = u->uc_mcontext.sp; pc = u->uc_mcontext.pc;
#else
    (void)u; (void)x; (void)sp; (void)pc; (void)out; (void)cap; (void)s2a_fatal_guest_pc; return 0;   // 非 aarch64：没有 x0–x28 现场，不打；s2a_fatal_guest_pc 只在下面 aarch64 读（crash.c 照常赋值）
#endif
#if defined(__aarch64__)
    if (!s2a_fatal_guest_pc || !s2a_fatal_guest_pc(pc)) return 0;
    return s2a_reg_raw_fmt(out, cap, x, sp, s2a_fatal_in_module, s2a_rr_maps_ok, s2a_rr_kread);
#endif
}
static void s2a_android_fatal(int sig, const siginfo_t *si, uintptr_t pc, uintptr_t sp, void *context) {
    uintptr_t addr = (uintptr_t)si->si_addr;
    const struct sigaction *old = s2a_android_fatal_chainable(sig, context);
    if (!s2a_android_fatal_dup(sig, addr, pc)) {
        size_t ml = s2a_maps_refresh();
        s2a_android_fatal_line(sig, addr, pc, sp, old != NULL, s2a_fatal_ctx_fp(context), s2a_maps_buf, ml);
        static char scene[4096];   // 处理器里不分配：静态缓冲（同址重复已被 dup 压掉，并发两线程同时致命时后写者覆盖前者，只损现场行）
        s2a_fatal_emit(scene, s2a_android_fatal_scene(scene, sizeof scene, context, addr, pc, s2a_maps_buf, ml));
        static char rraw[S2A_REG_RAW_CAP];   // 排在致命行与现场行之后：这段读写不完，前两段也已落盘
        s2a_fatal_emit(rraw, s2a_android_reg_raw(rraw, sizeof rraw, context));
    }
    if (old) { s2a_android_fatal_chain(sig, old, si, context); return; }
    // 没有可链回的处理器（旧处置缺省 / 忽略）：恢复旧处置重放 / 重投，与现行一致
    if (s2a_android_fatal_restore(sig, si)) return;
    _exit(128 + sig);
}
