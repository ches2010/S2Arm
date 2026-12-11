// 宿主单测：Android fatal 行写完后链回旧处置（不拆自己的处理器）或恢复处置并重放 / 重投，
// 子进程必须按原信号终止（WIFSIGNALED），而不是 _exit(128 + sig)；安装前已有处理器
//（系统 debuggerd handler / NativeAOT NRE 转换的替身）时必须优先链回，且链回后本库处置仍在位
//（11-05 BotW qbotw8e：fatal 拆处置后，另一线程的例行缺页顶罪成死因）。
// 链回按内核投递语义补掩码（sa_mask ∪ 本信号，SA_NODEFER 不加），旧处理器改写 ucontext /
// signal(SIG_DFL) 后返回、非 SA_SIGINFO 形态都要兜住；fatal 行只压「与上一行完全相同
// (sig,addr,pc)」的重复（自环形态），不耗预算。异步投递（raise / kill，si_code <= 0）
// 不能靠返回重放；先装本库处理器再 remember 不能自环。
// 帧链（#1555）：fatal 行沿 ucontext x29 逐层打返回地址 + 模块偏移，至多 16 层，fp 严格递增
// 且 16 字节对齐、每层落可读映射；违反即停标 chain=broken@N。伪造帧记录放静态区（真实可读
// 内存）、maps 文本手工构造做单元级例；端到端例把真实信号现场的 fp 换指伪链全链路验证。
// 直接包含生产实现 crash_android_fatal.inc；macOS / Linux 宿主都跑，不需要设备。
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "../src/native.h"
#include "../src/crash_android_fatal.inc"
#include <pthread.h>
#include <setjmp.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/ucontext.h>
#include <sys/wait.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

static int bad, n;
static uint64_t t_rr_mod_addr;   // ㉘：假装这个地址在游戏模块里
static int t_rr_in_mod(uint64_t a) { return a == t_rr_mod_addr; }
#if defined(__aarch64__)   // 下面两个只给 ㉘㉙ 用，那两组用例只在 aarch64 编（x1 / x2 寄存器与 ucontext 布局）：别的架构不定义，免 -Werror 未用定义
static uint64_t g_wild_blk[8] __attribute__((aligned(64))) = {0x5eed000000000001ull, 0x5eed000000000002ull, 0x5eed000000000003ull, 0x5eed000000000004ull,
                                                          0x5eed000000000005ull, 0x5eed000000000006ull, 0x5eed000000000007ull, 0x5eed000000000008ull};   // ㉙
static int t_rr_any_pc(uint64_t a) { (void)a; return 1; }   // ㉘㉙：把现场 pc 当成游戏代码
#endif
static void eq(const char *what, long long want, long long got) {
    n++;
    if (want != got) { printf("✗ %s：期望 %lld → 真结果 %lld\n", what, want, got); bad++; }
}

static void marker(const char *s) { ssize_t w = write(g_s2a_logfd, s, strlen(s)); (void)w; }

static void previous_handler(int sig, siginfo_t *si, void *context) {
    (void)sig; (void)si; (void)context;
    marker("previous-handler\n");
    _exit(42);
}

// NativeAOT NRE 转换替身：「认领」故障并跳回恢复点，进程存活——等价于运行时改写 ucontext 返回
static sigjmp_buf g_recover;
static volatile int g_converted;
static void converter_handler(int sig, siginfo_t *si, void *context) {
    (void)sig; (void)si; (void)context;
    marker("converter\n");
    siglongjmp(g_recover, (int)++g_converted);
}

// NativeAOT 真实路径替身：不改栈、只把 ucontext 的 pc 改指到续跑函数后正常返回——
// 内核 sigreturn 后落在 post_fault，进程续跑（覆盖「改写现场返回」的链回形态）
static void post_fault(void);
static void ctx_set_pc(void *context, uintptr_t pc) {
    ucontext_t *u = context;
#if defined(__APPLE__) && defined(__aarch64__)
    u->uc_mcontext->__ss.__pc = pc;
#elif defined(__APPLE__)
    u->uc_mcontext->__ss.__rip = pc;
#elif defined(__aarch64__)
    u->uc_mcontext.pc = pc;
#elif defined(__x86_64__)
    u->uc_mcontext.gregs[REG_RIP] = (greg_t)pc;
#else
    (void)u; (void)pc;
#endif
}
static void skip_handler(int sig, siginfo_t *si, void *context) {
    (void)sig; (void)si;
    marker("skip-handler\n");
    ctx_set_pc(context, (uintptr_t)&post_fault);
}
static void post_fault(void) {   // 被改写 pc 后经 sigreturn 落到这里；不返回
    marker("resumed\n");
    abort();
}

// bionic debuggerd 替身：记 tombstone 后 signal(SIG_DFL) 再返回——重放按新处置即死
static void dfl_handler(int sig, siginfo_t *si, void *context) {
    (void)si; (void)context;
    marker("dfl-handler\n");
    signal(sig, SIG_DFL);
}

// 非 SA_SIGINFO 旧处置替身：只有 sa_handler(int) 形态可用
static void plain_handler(int sig) {
    (void)sig;
    marker("plain-handler\n");
    _exit(43);
}

// 掩码替身：sa_mask 含 SIGUSR1；g_mask_want_sig = 期望的本信号阻塞态。
//   g_page 非空时修页返回（同时验证返回后掩码被还原、重放成功续跑）。
static volatile int g_mask_want_sig;
static void *g_page;
static void mask_handler(int sig, siginfo_t *si, void *context) {
    (void)si; (void)context;
    sigset_t cur;
    sigprocmask(SIG_SETMASK, NULL, &cur);
    int ok = sigismember(&cur, SIGUSR1) == 1 && sigismember(&cur, sig) == g_mask_want_sig;
    marker(ok ? "mask-ok\n" : "mask-bad\n");
    if (g_page) { mprotect(g_page, 4096, PROT_READ | PROT_WRITE); return; }
    _exit(44);
}

static void fatal_handler(int sig, siginfo_t *si, void *context) {
    s2a_android_fatal(sig, si, 0, 0, context);
}

// ———— 帧链（#1555）：伪造帧记录放静态区（真实可读内存），maps 文本手工构造 ————
static uint64_t g_chain[32][2] __attribute__((aligned(16)));
// g_chain 前 depth 个连成 {prev fp, ra} 链：ra 落在伪代码段 libgame.so，尾 fp = 0。
static void chain_build(int depth) {
    for (int i = 0; i < depth; ++i) {
        g_chain[i][0] = (uint64_t)&g_chain[i + 1];
        g_chain[i][1] = 0x7000000000 + (uint64_t)i * 0x40;
    }
    g_chain[depth - 1][0] = 0;
}
// 造一份 maps 文本：[flo,fhi) 标可读（帧记录区），两段伪代码段给返回地址解析模块偏移。
static size_t make_maps(char *b, size_t cap, uint64_t flo, uint64_t fhi) {
    int n = snprintf(b, cap,
        "%012llx-%012llx rw-p 00000000 00:00 0\n"
        "00007000000000-00007000100000 r-xp 00001000 00:00 0 /data/app/libgame.so\n"
        "00007000100000-00007000200000 r-xp 00020000 00:00 0 /data/app/libcore.so\n",
        (unsigned long long)flo, (unsigned long long)fhi);
    return n > 0 ? (size_t)n : 0;
}
// 造一份「映像裂开」的 maps 文本（#1365）：base.apk 内嵌库（'!' 路径）在 VA 上连排四段——
//   ELF 头 r--p、正文 r-xp、GS cookie 页被改成 r--p、正文续 r-xp，file offset 连续。
//   s3off / s3ino 可调：offset 断或 inode 不同都能验证「不合并」的负对照。
static size_t make_maps_split(char *b, size_t cap, uint64_t flo, uint64_t fhi,
                              uint64_t s3off, uint64_t s3ino) {
    int n = snprintf(b, cap,
        "%012llx-%012llx rw-p 00000000 00:00 0\n"
        "00007000000000-00007000008000 r--p 001c7000 fd:00 1234 /data/app/base.apk!/lib/arm64-v8a/libgame.so\n"
        "00007000008000-00007000016000 r-xp 001cf000 fd:00 1234 /data/app/base.apk!/lib/arm64-v8a/libgame.so\n"
        "00007000016000-00007000017000 r--p 001dd000 fd:00 1234 /data/app/base.apk!/lib/arm64-v8a/libgame.so\n"
        "00007000017000-00007000024000 r-xp %08llx fd:00 %llu /data/app/base.apk!/lib/arm64-v8a/libgame.so\n",
        (unsigned long long)flo, (unsigned long long)fhi,
        (unsigned long long)s3off, (unsigned long long)s3ino);
    return n > 0 ? (size_t)n : 0;
}
// ucontext fp 改指（端到端例把真实现场的 x29 换指伪链）；平台分支同 ctx_set_pc。
static void ctx_set_fp(void *context, uint64_t fp) {
    ucontext_t *u = context;
#if defined(__APPLE__) && defined(__aarch64__)
    u->uc_mcontext->__ss.__fp = fp;
#elif defined(__APPLE__)
    u->uc_mcontext->__ss.__rbp = fp;
#elif defined(__aarch64__)
    u->uc_mcontext.regs[29] = fp;
#elif defined(__x86_64__)
    u->uc_mcontext.gregs[REG_RBP] = (greg_t)fp;
#else
    (void)u; (void)fp;
#endif
}
static void fatal_chain_handler(int sig, siginfo_t *si, void *context) {
    ctx_set_fp(context, (uint64_t)&g_chain[0]);
    s2a_android_fatal(sig, si, 0, 0, context);
}
// 直接调 fatal 行函数（不走信号、不死进程）：g_s2a_logfd 指临时文件，读回输出。
static void emit_line(char *out, size_t cap, uint64_t pc, int chained, uint64_t fp,
                      const char *maps, size_t mlen) {
    char path[] = "/tmp/t_caf_line_XXXXXX";
    int fd = mkstemp(path);
    if (fd < 0) { out[0] = 0; return; }
    g_s2a_logfd = fd;
    s2a_android_fatal_line(11, 0xdead, pc, 0x7fff0000, chained, fp, maps, mlen);
    lseek(fd, 0, SEEK_SET);
    ssize_t k = read(fd, out, cap - 1);
    out[k > 0 ? k : 0] = 0;
    close(fd);
    unlink(path);
}
static int count_frames(const char *out) {   // 行里 fK= 记号个数 = 实际打出的层数
    int k = 0;
    for (int i = 0; i < 32; ++i) {
        char w[8];
        snprintf(w, sizeof w, " f%d=", i);
        if (strstr(out, w)) k++;
    }
    return k;
}

static int install_handler_fl(int sig, void (*fn)(int, siginfo_t *, void *), int flags) {
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = fn;
    sa.sa_flags = SA_SIGINFO | flags;
    sigemptyset(&sa.sa_mask);
    return sigaction(sig, &sa, NULL);
}
static int install_handler(int sig, void (*fn)(int, siginfo_t *, void *)) {
    return install_handler_fl(sig, fn, 0);
}
// 非 SA_SIGINFO 处置（sa_handler 单参形态）
static int install_plain(int sig, void (*fn)(int)) {
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = fn;
    sigemptyset(&sa.sa_mask);
    return sigaction(sig, &sa, NULL);
}
// sa_mask 带 SIGUSR1 的 SA_SIGINFO 处置（掩码替身专用）
static int install_masked(int sig, void (*fn)(int, siginfo_t *, void *), int flags) {
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = fn;
    sa.sa_flags = SA_SIGINFO | flags;
    sigemptyset(&sa.sa_mask);
    sigaddset(&sa.sa_mask, SIGUSR1);
    return sigaction(sig, &sa, NULL);
}

enum { TRIG_ABORT, TRIG_NULL, TRIG_RAISE, TRIG_KILL };
enum { MODE_DEFAULT, MODE_CHAIN, MODE_SELF, MODE_CONVERT, MODE_SKIP, MODE_DFL,
       MODE_PLAIN, MODE_MASK_FIX, MODE_MASK_BLK, MODE_MASK_NOD,
       MODE_NOFD, MODE_FRAME_CHAIN, MODE_WILD };

static void segv_write(void) { volatile int *p = (volatile int *)0; *p = 1; }
static void segv_write_alt(void) { volatile int *p = (volatile int *)0x40; *p = 1; }
static void page_write(void) { volatile int *p = g_page; *p = 1; }

static pid_t child_crash(int sig, int trigger, int mode, int fd) {
    pid_t pid = fork();
    if (pid != 0) return pid;
    g_s2a_logfd = fd;
    if (mode == MODE_NOFD) {   // fd 耗尽型崩溃：子进程全程不能 open，maps 必读不到 → 行只打 pc/sp
        struct rlimit z = {0, 0};
        setrlimit(RLIMIT_NOFILE, &z);
        s2a_maps_len = 0;
    }
    if (mode == MODE_FRAME_CHAIN) {   // 注入 maps 快照 + 5 层伪链；真实现场 x29 换指伪链走全链路
        s2a_maps_len = make_maps(s2a_maps_buf, sizeof s2a_maps_buf,
                                 (uint64_t)&g_chain[0] & ~0xFFFull,
                                 ((uint64_t)&g_chain[0] & ~0xFFFull) + 0x1000);
        s2a_maps_frozen = 1;
        chain_build(5);
        s2a_android_fatal_remember(sig, fatal_chain_handler);
        if (install_handler(sig, fatal_chain_handler)) _exit(92);
        segv_write();
        _exit(93);
    }
    if (mode == MODE_WILD) {   // ㉙ 故意野指针：x1 指已知内容的一块、x2 指 PROT_NONE 页并从它读，真信号走 s2a_android_fatal 全链路
#if defined(__aarch64__)
        uint8_t *bad_page = mmap(NULL, 0x4000, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
        if (bad_page == MAP_FAILED) _exit(97);
#if defined(__APPLE__)   // 苹果没有 /proc/self/maps：手搭一份快照（真机 / Linux 读真映射表）
        s2a_maps_len = (size_t)snprintf(s2a_maps_buf, sizeof s2a_maps_buf, "%llx-%llx rw-p 00000000 00:00 0 [anon:wild]\n%llx-%llx ---p 00000000 00:00 0 [anon:bad]\n",
                                        (unsigned long long)(uintptr_t)g_wild_blk, (unsigned long long)(uintptr_t)g_wild_blk + sizeof g_wild_blk,
                                        (unsigned long long)(uintptr_t)bad_page, (unsigned long long)(uintptr_t)bad_page + 0x4000);
        s2a_maps_frozen = 1;
#endif
        // 读 PROT_NONE 页：Linux / 安卓是 SIGSEGV，苹果是 SIGBUS——两个都装
        s2a_fatal_guest_pc = t_rr_any_pc;
        s2a_android_fatal_remember(SIGSEGV, fatal_handler); s2a_android_fatal_remember(SIGBUS, fatal_handler);
        if (install_handler(SIGSEGV, fatal_handler) || install_handler(SIGBUS, fatal_handler)) _exit(92);
        register uint64_t r1 __asm__("x1") = (uint64_t)(uintptr_t)g_wild_blk + 3;
        register uint64_t r2 __asm__("x2") = (uint64_t)(uintptr_t)bad_page + 0x822;
        register uint64_t r3 __asm__("x3");
        __asm__ volatile("ldp %0, xzr, [%1]" : "=r"(r3) : "r"(r2), "r"(r1) : "memory");
        (void)r3;
#endif
        _exit(93);
    }
    if (mode == MODE_CHAIN && install_handler(sig, previous_handler)) _exit(90);
    if (mode == MODE_CONVERT && install_handler(sig, converter_handler)) _exit(90);
    if (mode == MODE_SKIP && install_handler(sig, skip_handler)) _exit(90);
    if (mode == MODE_DFL && install_handler(sig, dfl_handler)) _exit(90);
    if (mode == MODE_PLAIN && install_plain(sig, plain_handler)) _exit(90);
    if (mode == MODE_MASK_FIX || mode == MODE_MASK_BLK || mode == MODE_MASK_NOD) {
        g_mask_want_sig = (mode != MODE_MASK_NOD);   // NOD 期不阻塞本信号；FIX / BLK 期阻塞
        if (mode == MODE_MASK_FIX) {
            g_page = mmap(NULL, 4096, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
            if (g_page == MAP_FAILED) _exit(97);
        }
        if (install_masked(sig, mask_handler, mode == MODE_MASK_NOD ? SA_NODEFER : 0)) _exit(90);
    }
    if (mode == MODE_SELF && install_handler(sig, fatal_handler)) _exit(91);
    s2a_android_fatal_remember(sig, fatal_handler);
    // 掩码判别例把本库处置装成 SA_NODEFER：内核投递不阻塞本信号，
    //   链回时「本信号该不该被阻塞」才能只由链回代码决定
    int own_nodefer = (mode == MODE_MASK_BLK || mode == MODE_MASK_NOD) ? SA_NODEFER : 0;
    if (install_handler_fl(sig, fatal_handler, own_nodefer)) _exit(92);
    if (mode == MODE_CONVERT || mode == MODE_SKIP) {   // 收尾的 SIGABRT 也要走本库 fatal
        s2a_android_fatal_remember(SIGABRT, fatal_handler);
        if (install_handler(SIGABRT, fatal_handler)) _exit(92);
    }
    if (mode == MODE_SELF) alarm(2);   // 自环时不能把测试挂死：2 秒后 SIGALRM 结束，判据会红
    if (mode == MODE_CONVERT) {
        alarm(3);   // 转换链断档时不能让测试挂死
        // 旧处置「认领」故障后进程存活（NRE 转换语义）：后续同信号必须仍走本库 fatal——
        // 若本库处置被拆掉，第二次缺页直接进旧处理器，没有第二行 fatal（BotW qbotw8e 顶罪机制）。
        // 去重只压「与上一行完全相同」：同址紧挨的第 4 次缺页没行；不同址的第 2 / 3 次各有行。
        switch (sigsetjmp(g_recover, 1)) {
        case 0: segv_write(); _exit(94);      // (11, addr 0)     → 行 1
        case 1: segv_write_alt(); _exit(95);  // (11, addr 0x40)  → 行 2（处置仍在位）
        case 2: segv_write(); _exit(97);      // (11, addr 0)     → 行 3（与上一行不同址）
        case 3: segv_write(); _exit(98);      // (11, addr 0)     → 与行 3 完全相同 → 压制
        default: abort();   // 第四次转换后结束：SIGABRT 走本库 fatal 收尾
        }
    }
    if (mode == MODE_SKIP) {
        alarm(3);   // pc 改写失灵时重放会自环，不能挂死
        segv_write();   // 替身把 pc 改指 post_fault：正常流程回不到这里
        _exit(96);
    }
    if (mode == MODE_MASK_FIX) {
        page_write();   // 替身修页后返回：重放成功、续走到这里
        sigset_t cur;
        sigprocmask(SIG_SETMASK, NULL, &cur);
        marker(sigismember(&cur, SIGUSR1) ? "mask-kept\n" : "mask-restored\n");
        _exit(45);
    }
    switch (trigger) {
    case TRIG_ABORT: abort(); break;
    case TRIG_NULL: segv_write(); break;
    case TRIG_RAISE: raise(sig); break;
    case TRIG_KILL: kill(getpid(), sig); break;
    }
    _exit(93);
}

// 跑一个子进程，读回日志。返回 wait status。
static int run_case(int sig, int trigger, int mode, char *out, size_t cap) {
    char path[256]; const char *td = getenv("TMPDIR");   // 真机（adb shell）没有 /tmp：跟 TMPDIR
    snprintf(path, sizeof path, "%s/t_crash_android_fatal_XXXXXX", td && *td ? td : "/tmp");
    int fd = mkstemp(path);
    if (fd < 0) { out[0] = 0; return -1; }
    pid_t c = child_crash(sig, trigger, mode, fd);
    int ws = 0;
    if (c > 0) waitpid(c, &ws, 0);
    lseek(fd, 0, SEEK_SET);
    ssize_t k = read(fd, out, cap - 1);
    out[k > 0 ? k : 0] = 0;
    close(fd);
    unlink(path);
    return ws;
}

static int count_lines(const char *out) {
    int lines = 0;
    for (const char *p = out; (p = strstr(p, "[s2a] Android fatal signal ")); p++) lines++;
    return lines;
}

static int count_sig(const char *out, int sig) {
    char want[48];
    snprintf(want, sizeof want, "[s2a] Android fatal signal %02d", sig);
    int lines = 0;
    for (const char *p = out; (p = strstr(p, want)); p++) lines++;
    return lines;
}

static int count_str(const char *out, const char *what) {
    int hits = 0;
    for (const char *p = out; (p = strstr(p, what)); p++) hits++;
    return hits;
}

static void check_fatal_line(const char *out, int sig) {
    char want[48];
    snprintf(want, sizeof want, "[s2a] Android fatal signal %02d addr=", sig);
    const char *line = strstr(out, "[s2a] Android fatal signal ");
    eq("fatal 行写出且信号号正确", 1, strstr(out, want) != NULL);
    eq("fatal 行带 pc / sp", 1, line && strstr(line, " pc=") != NULL && strstr(line, " sp=") != NULL);
    eq("fatal 行以换行结束", 1, line && strchr(line, '\n') != NULL);
}

static void check_signal(int sig, int ws, const char *what) {
    eq(what, 1, WIFSIGNALED(ws));
    eq(what, sig, WIFSIGNALED(ws) ? WTERMSIG(ws) : -1);
}

// 现场注记（#2464）：注记只属于记它的线程；别的线程的注记、清掉的注记都不能出现在本线程的致命行里
static void *note_other_thread(void *arg) { (void)arg; s2a_fatal_note("pipe vs=ffffffffffffffff"); return NULL; }
static void check_fatal_note(char *out, size_t cap) {
    s2a_fatal_note("pipe vs=0011223344556677 fs=8899aabbccddeeff");
    emit_line(out, cap, 0x7000000080, 0, 0, NULL, 0);
    eq("注记：本线程记的注记出现在致命行（doing=pipe vs=… fs=…）", 1, count_str(out, " doing=pipe vs=0011223344556677 fs=8899aabbccddeeff"));
    s2a_fatal_note(NULL);
    pthread_t t; pthread_create(&t, NULL, note_other_thread, NULL); pthread_join(t, NULL);
    emit_line(out, cap, 0x7000000080, 0, 0, NULL, 0);
    eq("注记：本线程清掉后、别的线程记了，致命行都不带 doing=", 0, count_str(out, " doing="));
    s2a_fatal_note("cpipe cs=0102030405060708");
    emit_line(out, cap, 0x7000000080, 1, 0, NULL, 0);
    eq("注记：doing= 在 chained 之前", 1, count_str(out, " doing=cpipe cs=0102030405060708 chained"));
    s2a_fatal_note(NULL);
}

// 建计算管线时驱动崩（Mali 族 doing=cpipe）：本线程挂的 SPIR-V 跟在致命行后按十六进制分行写出，玩家诊断包里就有那条着色器
//   期望值手算：3 字节 01 ab ff → 一行 "[s2a] fatal spv cs=… 1/1 01abff"；2500 字节按每行 1024 字节分 3 行
static const unsigned char g_blob3[3] = {0x01, 0xab, 0xff};
static unsigned char g_blob_big[2500];
static void *blob_other_thread(void *arg) { (void)arg; s2a_fatal_note("cpipe cs=ffffffffffffffff"); s2a_fatal_note_blob(g_blob3, sizeof g_blob3); return NULL; }
static void check_fatal_spv(char *out, size_t cap) {
    s2a_fatal_note("cpipe cs=0102030405060708");
    s2a_fatal_note_blob(g_blob3, sizeof g_blob3);
    emit_line(out, cap, 0x7000000080, 0, 0, NULL, 0);
    eq("SPIR-V：致命行后跟一行十六进制，带程序键与分片号", 1, count_str(out, "\n[s2a] fatal spv cs=0102030405060708 bytes=3 1/1 01abff\n"));
    eq("SPIR-V：致命行在前", 1, strstr(out, "Android fatal signal") < strstr(out, "fatal spv"));
    for (size_t i = 0; i < sizeof g_blob_big; ++i) g_blob_big[i] = (unsigned char)i;
    s2a_fatal_note_blob(g_blob_big, sizeof g_blob_big);
    emit_line(out, cap, 0x7000000080, 0, 0, NULL, 0);
    eq("SPIR-V：2500 字节分 3 行", 3, count_str(out, "[s2a] fatal spv cs=0102030405060708 bytes=2500 "));
    eq("SPIR-V：末行编号 3/3", 1, count_str(out, " 3/3 "));
    eq("SPIR-V：首行以 000102 开头", 1, count_str(out, " 1/3 000102"));
    s2a_fatal_note(NULL);
    emit_line(out, cap, 0x7000000080, 0, 0, NULL, 0);
    eq("SPIR-V：注记清掉后不再写", 0, count_str(out, "fatal spv"));
    pthread_t t; pthread_create(&t, NULL, blob_other_thread, NULL); pthread_join(t, NULL);
    emit_line(out, cap, 0x7000000080, 0, 0, NULL, 0);
    eq("SPIR-V：别的线程挂的不写进本线程的致命现场", 0, count_str(out, "fatal spv"));
}

// 最近绑定的管线环（Mali 甲族：GPU 执行期出错、驱动在别的线程崩）：别的线程记的管线也要出现在本线程的致命行，新在前、只打最近 8 条
static void *ring_other_thread(void *arg) {
    (void)arg;
    s2a_fatal_pipe_note(0x1111111111111111ull, 0x2222222222222222ull, 0);
    s2a_fatal_pipe_note(0x0102030405060708ull, 0, 1);
    s2a_fatal_pipe_note(0x3333333333333333ull, 0x4444444444444444ull, 0);
    return NULL;
}
static void check_fatal_pipe_ring(char *out, size_t cap) {
    emit_line(out, cap, 0x7000000080, 0, 0, NULL, 0);
    eq("管线环：还没记过时致命行不带 recent=", 0, count_str(out, " recent="));
    pthread_t t; pthread_create(&t, NULL, ring_other_thread, NULL); pthread_join(t, NULL);
    emit_line(out, cap, 0x7000000080, 0, 0, NULL, 0);
    eq("管线环：别的线程记的 3 条出现在本线程致命行，新在前（图形 vs:fs，计算 cs+键）", 1,
       count_str(out, " recent=3333333333333333:4444444444444444,cs0102030405060708,1111111111111111:2222222222222222"));
    for (uint64_t k = 1; k <= 20; ++k) s2a_fatal_pipe_note(k, k << 32, 0);
    emit_line(out, cap, 0x7000000080, 0, 0, NULL, 0);
    eq("管线环：记满 20 条只打最近 8 条（第 20 条在前、第 13 条在后）", 1,
       count_str(out, " recent=0000000000000014:0000001400000000,0000000000000013:0000001300000000,0000000000000012:0000001200000000,"
                      "0000000000000011:0000001100000000,0000000000000010:0000001000000000,000000000000000f:0000000f00000000,"
                      "000000000000000e:0000000e00000000,000000000000000d:0000000d00000000"));
    eq("管线环：第 12 条已挤出最近 8 条", 0, count_str(out, "000000000000000c:"));
}

int main(void) {
    static char out[8192];
    check_fatal_note(out, sizeof out);
    check_fatal_spv(out, sizeof out);
    check_fatal_pipe_ring(out, sizeof out);
    // ① SIGABRT：abort() 必须按 SIGABRT 终止，不是 exit(134)；无旧处置可链 → 行尾无 chained
    int ws = run_case(SIGABRT, TRIG_ABORT, MODE_DEFAULT, out, sizeof out);
    check_fatal_line(out, SIGABRT);
    check_signal(SIGABRT, ws, "① abort：按 SIGABRT 终止");
    eq("① 恢复重放路径：行尾无 chained 标记", 0, count_str(out, " chained"));
    // ② SIGSEGV：空指针写必须按 SIGSEGV 终止，不是 exit(139)
    ws = run_case(SIGSEGV, TRIG_NULL, MODE_DEFAULT, out, sizeof out);
    check_fatal_line(out, SIGSEGV);
    check_signal(SIGSEGV, ws, "② 空指针写：按 SIGSEGV 终止");
    // ㉓ 现场行（12-03）：同一次真实空指针写，fatal 行后还要有寄存器 / pc 附近指令 / 两个地址所在段
#if defined(__aarch64__)
    eq("㉓ 寄存器行：x0..x28 + fp / lr / sp / pc / pst 都在", 1,
       strstr(out, "[s2a] fatal regs x0=") && strstr(out, " x28=") && strstr(out, " fp=") && strstr(out, " lr=") && strstr(out, " pst="));
#endif
    {
        const char *c = strstr(out, "[s2a] fatal code@"), *ce = c ? strchr(c, '\n') : NULL;
        int marked = 0, unread = 0;
        for (const char *q = c; q && q < ce; ++q) { marked += *q == '>'; unread += *q == '?'; }
        eq("㉓ 指令行：pc 处标 > 恰 1 次", 1, marked);
        eq("㉓ 指令行：pc 在可读代码段，64 字节都读到（无 ??）", 0, unread);
    }
#if defined(__linux__)
    {   // 按本进程可执行文件的路径认段（mk 编出 t_crash_android_fatal，CMake 编出 crash_android_fatal_test）
        char exe[4096]; ssize_t en = readlink("/proc/self/exe", exe, sizeof exe - 1);
        const char *s = strstr(out, "[s2a] fatal seg pc: "), *se = s ? strchr(s, '\n') : NULL;
        if (en > 0) exe[en] = 0;
        eq("㉓ pc 所在段是测试程序自身", 1, en > 0 && se && (size_t)(se - s) >= (size_t)en && memmem(s, (size_t)(se - s), exe, (size_t)en) != NULL);
    }
    eq("㉓ 故障地址 0 不在任何段", 1, strstr(out, "[s2a] fatal seg addr: 未映射\n") != NULL);
#else
    eq("㉓ 没有 /proc/self/maps 的平台：段行如实写 maps 不可得", 1,
       strstr(out, "[s2a] fatal seg pc: maps 不可得\n") && strstr(out, "[s2a] fatal seg addr: maps 不可得\n"));
#endif
    // ③ 异步 raise(SIGFPE)：si_code <= 0，返回不会重放，必须原样重投
    ws = run_case(SIGFPE, TRIG_RAISE, MODE_DEFAULT, out, sizeof out);
    check_fatal_line(out, SIGFPE);
    check_signal(SIGFPE, ws, "③ raise(SIGFPE)：按 SIGFPE 终止");
    // ④ 异步 kill(SIGSEGV)：si_code = SI_USER，同上
    ws = run_case(SIGSEGV, TRIG_KILL, MODE_DEFAULT, out, sizeof out);
    check_fatal_line(out, SIGSEGV);
    check_signal(SIGSEGV, ws, "④ kill(SIGSEGV)：按 SIGSEGV 终止");
    // ⑤ 安装前已有处理器：优先链回它（debuggerd handler 的替身），而不是恢复后落到 SIG_DFL
    ws = run_case(SIGSEGV, TRIG_NULL, MODE_CHAIN, out, sizeof out);
    check_fatal_line(out, SIGSEGV);
    eq("⑤ 链回原处理器：原处理器被调用", 1, strstr(out, "previous-handler") != NULL);
    eq("⑤ 链回原处理器：原处理器的退出码", 42, WIFEXITED(ws) ? WEXITSTATUS(ws) : -1);
    eq("⑤ 链回路径：行尾带 chained 标记", 1, count_str(out, " chained"));
    // ⑥ 自环防护：先装本库 handler 再 remember，原处置应视为无效并回落 SIG_DFL（不是无限重放）
    ws = run_case(SIGSEGV, TRIG_NULL, MODE_SELF, out, sizeof out);
    check_signal(SIGSEGV, ws, "⑥ 先装本库 handler：仍按 SIGSEGV 终止（不是 SIGALRM）");
    eq("⑥ 先装本库 handler：只写一行 fatal（没有自环）", 1, count_lines(out));
    // ⑦ 转换链回存活后处置仍在位 + 去重（顶罪机制与刷屏压制回归）：
    //    旧处置 siglongjmp 认领 4 次缺页，第 4 次与第 3 次 (sig,addr,pc) 完全相同 → 压制；
    //    修前第二行缺失（缺页直接进旧处理器），全放行打 4 行——3 行 SEGV + 1 行 SIGABRT 收尾
    ws = run_case(SIGSEGV, TRIG_NULL, MODE_CONVERT, out, sizeof out);
    eq("⑦ 转换链回：SEGV 的 fatal 行数", 3, count_sig(out, SIGSEGV));
    eq("⑦ 转换链回：addr 0 的 SEGV 行（缺页 1 / 3 各一行）", 2, count_str(out, "signal 11 addr=0000000000000000"));
    eq("⑦ 转换链回：addr 0x40 的 SEGV 行（缺页 2）", 1, count_str(out, "signal 11 addr=0000000000000040"));
    eq("⑦ 转换链回：SEGV 行都带 chained", 3, count_str(out, " chained"));
    eq("⑦ 转换链回：收尾 SIGABRT 的 fatal 行数", 1, count_sig(out, SIGABRT));
    eq("⑦ 转换链回：旧处理器被链回 4 次（压制只省日志、不省链回）", 4, count_str(out, "converter\n"));
    check_signal(SIGABRT, ws, "⑦ 转换链回：按 SIGABRT 终止");
    // ⑧ ucontext pc 改写后返回（NativeAOT 真实路径替身）：进程经 sigreturn 续跑到 post_fault，
    //    再 abort 收尾——证明链回不依赖 siglongjmp 形态
    ws = run_case(SIGSEGV, TRIG_NULL, MODE_SKIP, out, sizeof out);
    eq("⑧ pc 改写链回：SEGV 的 fatal 行数", 1, count_sig(out, SIGSEGV));
    eq("⑧ pc 改写链回：替身被链回", 1, count_str(out, "skip-handler\n"));
    eq("⑧ pc 改写链回：sigreturn 后续跑到 post_fault", 1, count_str(out, "resumed\n"));
    check_signal(SIGABRT, ws, "⑧ pc 改写链回：按 SIGABRT 终止");
    // ⑨ 旧处置 signal(SIG_DFL) 后返回（bionic debuggerd 形态）：重放按新处置即死，
    //    归因仍在真故障线程本信号
    ws = run_case(SIGSEGV, TRIG_NULL, MODE_DFL, out, sizeof out);
    eq("⑨ DFL 链回：SEGV 的 fatal 行数", 1, count_sig(out, SIGSEGV));
    eq("⑨ DFL 链回：替身被链回", 1, count_str(out, "dfl-handler\n"));
    check_signal(SIGSEGV, ws, "⑨ DFL 链回：重放后按 SIGSEGV 终止");
    // ⑩ 非 SA_SIGINFO 旧处置：链回必须走 sa_handler(sig) 形态
    ws = run_case(SIGSEGV, TRIG_NULL, MODE_PLAIN, out, sizeof out);
    eq("⑩ 单参链回：SEGV 的 fatal 行数", 1, count_sig(out, SIGSEGV));
    eq("⑩ 单参链回：单参处理器被调用", 1, count_str(out, "plain-handler\n"));
    eq("⑩ 单参链回：处理器的退出码", 43, WIFEXITED(ws) ? WEXITSTATUS(ws) : -1);
    // ⑪ 掩码套用 + 返回还原：替身 sa_mask={SIGUSR1} 无 SA_NODEFER → 替身里 SIGUSR1 与本信号
    //    都阻塞；替身修页返回 → 掩码还原、重放成功续走。
    //    （PROT_NONE 页访问：macOS 给 SIGBUS、Linux / 安卓给 SIGSEGV——按平台取，11-05 Linux CTest 上用 SIGBUS 装替身没被调到、⑪ 三项红）
#ifdef __APPLE__
    ws = run_case(SIGBUS, TRIG_NULL, MODE_MASK_FIX, out, sizeof out);
#else
    ws = run_case(SIGSEGV, TRIG_NULL, MODE_MASK_FIX, out, sizeof out);
#endif
    eq("⑪ 掩码：替身里 sa_mask∪本信号 都阻塞", 1, count_str(out, "mask-ok\n"));
    eq("⑪ 掩码：无 mask-bad", 0, count_str(out, "mask-bad\n"));
    eq("⑪ 掩码：处理器返回后掩码还原", 1, count_str(out, "mask-restored\n"));
    eq("⑪ 掩码：重放续走后退出码", 45, WIFEXITED(ws) ? WEXITSTATUS(ws) : -1);
    // ⑫ 掩码补本信号：本库处置装 SA_NODEFER（内核不阻塞本信号）+ 替身无 SA_NODEFER
    //    → 替身里本信号必须被链回补上（期望阻塞）；不加就是红
    ws = run_case(SIGSEGV, TRIG_NULL, MODE_MASK_BLK, out, sizeof out);
    eq("⑫ 掩码：替身无 NODEFER → 本信号被补上", 1, count_str(out, "mask-ok\n"));
    eq("⑫ 掩码：无 mask-bad", 0, count_str(out, "mask-bad\n"));
    eq("⑫ 掩码：替身退出码", 44, WIFEXITED(ws) ? WEXITSTATUS(ws) : -1);
    // ⑬ 掩码免本信号：本库处置装 SA_NODEFER + 替身 SA_NODEFER → 替身里本信号必须仍不阻塞
    //    （期望不阻塞）；无脑加进去就是红
    ws = run_case(SIGSEGV, TRIG_NULL, MODE_MASK_NOD, out, sizeof out);
    eq("⑬ 掩码：替身 SA_NODEFER → 本信号不被加", 1, count_str(out, "mask-ok\n"));
    eq("⑬ 掩码：无 mask-bad", 0, count_str(out, "mask-bad\n"));
    eq("⑬ 掩码：替身退出码", 44, WIFEXITED(ws) ? WEXITSTATUS(ws) : -1);
    // ⑭ 帧链已知深度：5 层伪链全打出，每层返回地址 + 模块偏移逐字可核，无 broken
    static char mapsbuf[1024];
    uint64_t glo = (uint64_t)&g_chain[0] & ~0xFFFull;
    size_t ml = make_maps(mapsbuf, sizeof mapsbuf, glo, glo + 0x1000);
    chain_build(5);
    emit_line(out, sizeof out, 0x7000000080, 0, (uint64_t)&g_chain[0], mapsbuf, ml);
    eq("⑭ pc 所在模块偏移照打", 1, strstr(out, " mod=libgame.so+0000000000001080") != NULL);
    for (int i = 0; i < 5; ++i) {
        char w[96], lbl[48];
        snprintf(w, sizeof w, " f%d=%016llx/libgame.so+%016llx",
                 i, 0x7000000000ULL + (unsigned)i * 0x40, 0x1000ULL + (unsigned)i * 0x40);
        snprintf(lbl, sizeof lbl, "⑭ 第 %d 层返回地址+模块偏移", i);
        eq(lbl, 1, strstr(out, w) != NULL);
    }
    eq("⑭ 恰好 5 层", 5, count_frames(out));
    eq("⑭ 无 broken 标记", 0, count_str(out, "chain=broken"));
    // ⑮ 负对照：起始 x29 即坏（未 16 对齐）→ 0 层 + chain=broken@0，pc/sp 照打不崩；
    //    链中途折返（fp 不严格递增）→ 打出 3 层后标 broken@3
    emit_line(out, sizeof out, 0x7000000080, 0, (uint64_t)&g_chain[0] + 8, mapsbuf, ml);
    eq("⑮ 坏 x29 不打帧", 0, count_frames(out));
    eq("⑮ 坏 x29 标 broken@0", 1, count_str(out, " chain=broken@0"));
    eq("⑮ 坏 x29 pc/sp 照打", 1, strstr(out, " pc=") != NULL && strstr(out, " sp=") != NULL);
    chain_build(5);
    g_chain[2][0] = (uint64_t)&g_chain[1];
    emit_line(out, sizeof out, 0x7000000080, 0, (uint64_t)&g_chain[0], mapsbuf, ml);
    eq("⑮ 折返链打 3 层", 3, count_frames(out));
    eq("⑮ 折返链标 broken@3", 1, count_str(out, " chain=broken@3"));
    // ⑯ 帧链指向未映射页停在第一层：maps 只给第 0 帧这 16 字节可读，
    //    g_chain[0] 的 fp 递增且对齐、只是落在映射外 → 打 1 层 + chain=broken@1
    chain_build(5);
    ml = make_maps(mapsbuf, sizeof mapsbuf, (uint64_t)&g_chain[0], (uint64_t)&g_chain[0] + 16);
    emit_line(out, sizeof out, 0x7000000080, 0, (uint64_t)&g_chain[0], mapsbuf, ml);
    eq("⑯ 只打出第一层", 1, count_frames(out));
    eq("⑯ 标 broken@1", 1, count_str(out, " chain=broken@1"));
    // ⑰ 上限 16：20 层链只打 16 层；到上限截断是自然停、不标 broken
    chain_build(20);
    ml = make_maps(mapsbuf, sizeof mapsbuf, glo, glo + 0x1000);
    emit_line(out, sizeof out, 0x7000000080, 0, (uint64_t)&g_chain[0], mapsbuf, ml);
    eq("⑰ 到 16 层上限", 16, count_frames(out));
    eq("⑰ 无 f16", 0, strstr(out, " f16=") != NULL);
    eq("⑰ 上限截断不标 broken", 0, count_str(out, "chain=broken"));
    // ⑱ maps 拿不到（len 0）：行只打 addr / pc / sp，无 mod、无帧，不崩
    emit_line(out, sizeof out, 0x7000000080, 0, (uint64_t)&g_chain[0], mapsbuf, 0);
    eq("⑱ pc/sp 照打", 1, strstr(out, " pc=") != NULL && strstr(out, " sp=") != NULL);
    eq("⑱ 无 mod", 0, count_str(out, " mod="));
    eq("⑱ 无帧", 0, count_frames(out));
    // ⑲ 端到端 maps 读不到：子进程 RLIMIT_NOFILE=0 → open 必失败 → 只打 pc/sp、仍按原信号死
    ws = run_case(SIGSEGV, TRIG_NULL, MODE_NOFD, out, sizeof out);
    check_fatal_line(out, SIGSEGV);
    eq("⑲ 无 mod", 0, count_str(out, " mod="));
    eq("⑲ 无帧", 0, count_frames(out));
    check_signal(SIGSEGV, ws, "⑲ maps 读不到仍按 SIGSEGV 终止");
    // ⑳ 端到端帧链：真实 SIGSEGV 现场 x29 换指 5 层伪链 → 帧随 fatal 行打出、按原信号死
#if defined(__aarch64__)
    {   // ㉙ 故意野指针端到端：真信号、真映射表（苹果手搭）、真内核读
        static char wout[65536];
        int wws = run_case(SIGSEGV, TRIG_NULL, MODE_WILD, wout, sizeof wout);
#if defined(__APPLE__)
        const int wsig = SIGBUS; const char *wline = "[s2a] Android fatal signal 10";
#else
        const int wsig = SIGSEGV; const char *wline = "[s2a] Android fatal signal 11";
#endif
        eq("㉙ 野指针子进程按原信号终止（安卓 / Linux SIGSEGV、苹果 SIGBUS）", 1, WIFSIGNALED(wws) && WTERMSIG(wws) == wsig);
        char want[400];
        snprintf(want, sizeof want, "[s2a] 崩溃时寄存器内存：x1 %#llx 起 %#llx：5eed000000000001 5eed000000000002 5eed000000000003 5eed000000000004 5eed000000000005 5eed000000000006 5eed000000000007 5eed000000000008\n",
                 (unsigned long long)(uintptr_t)g_wild_blk + 3, (unsigned long long)(uintptr_t)g_wild_blk);
        eq("㉙ 崩溃日志里有 x1 那块的 8 个字", 1, strstr(wout, want) != NULL);
        eq("㉙ 野指针 x2（PROT_NONE 页）不读", 0, strstr(wout, "崩溃时寄存器内存：x2 ") != NULL);
        eq("㉙ 寄存器内存一段排在致命行之后", 1, strstr(wout, wline) && strstr(wout, wline) < strstr(wout, "崩溃时寄存器内存："));
        if (!strstr(wout, want)) printf("  ㉙ 日志原文：%.3000s\n", wout);
        else { const char *l = strstr(wout, "[s2a] 崩溃时寄存器内存："); const char *e = l ? strchr(l, '\n') : NULL;
               if (l && e) printf("  ㉙ 实打（共 %d 行）：%.*s\n", count_str(wout, "崩溃时寄存器内存："), (int)(e - l), l); }
    }
#endif
    ws = run_case(SIGSEGV, TRIG_NULL, MODE_FRAME_CHAIN, out, sizeof out);
    eq("⑳ 端到端 5 层", 5, count_frames(out));
    eq("⑳ 端到端第 0 层模块偏移", 1, strstr(out, " f0=0000007000000000/libgame.so+0000000000001000") != NULL);
    eq("⑳ 端到端第 4 层模块偏移", 1, strstr(out, " f4=0000007000000100/libgame.so+0000000000001100") != NULL);
    eq("⑳ 端到端无 broken", 0, count_str(out, "chain=broken"));
    check_signal(SIGSEGV, ws, "⑳ 端到端按 SIGSEGV 终止");
    // ㉑ 映像合并（#1365）：base.apk 内嵌库四段 r--p|r-xp|r--p|r-xp、VA 连排且 file offset
    //    连续 → 同一 ELF 映像；pc 与帧返回地址都换算回库内偏移，不因中间 r-- 页断开。
    //    pc=0x7000023040 的库内偏移 = pc - 映像首段 lo = 0x23040（APK 文件内口径会是 0x1ea040）
    ml = make_maps_split(mapsbuf, sizeof mapsbuf, glo, glo + 0x1000, 0x1de000, 1234);
    chain_build(2);
    g_chain[0][1] = 0x700000f100;   // 映像第二段（r-xp）
    g_chain[1][1] = 0x7000023040;   // 映像第四段（r-- 页之后）
    emit_line(out, sizeof out, 0x7000023040, 0, (uint64_t)&g_chain[0], mapsbuf, ml);
    eq("㉑ pc 换算回库内偏移", 1, strstr(out, " mod=libgame.so+0000000000023040") != NULL);
    eq("㉑ f0 库内偏移", 1, strstr(out, " f0=000000700000f100/libgame.so+000000000000f100") != NULL);
    eq("㉑ f1 跨 r-- 页仍是库内偏移", 1, strstr(out, " f1=0000007000023040/libgame.so+0000000000023040") != NULL);
    eq("㉑ 不打 APK 文件内偏移", 0, count_str(out, "+00000000001ea040"));
    // ㉒ 负对照：file offset 断（期望 001de000、实填 00999000）→ 末段不并入映像、按本段
    //    起算偏移（pc - 本段 lo = 0xc040）；同路径同 offset 但 inode 不同（另一文件）也不合并
    ml = make_maps_split(mapsbuf, sizeof mapsbuf, glo, glo + 0x1000, 0x999000, 1234);
    emit_line(out, sizeof out, 0x7000023040, 0, (uint64_t)&g_chain[0], mapsbuf, ml);
    eq("㉒ offset 断不合并：pc 按本段起算", 1, strstr(out, " mod=libgame.so+000000000000c040") != NULL);
    eq("㉒ offset 断不合并：f1 同口径", 1, strstr(out, " f1=0000007000023040/libgame.so+000000000000c040") != NULL);
    eq("㉒ offset 断不合并：无映像口径偏移", 0, count_str(out, "+0000000000023040"));
    ml = make_maps_split(mapsbuf, sizeof mapsbuf, glo, glo + 0x1000, 0x1de000, 5678);
    emit_line(out, sizeof out, 0x7000023040, 0, (uint64_t)&g_chain[0], mapsbuf, ml);
    eq("㉒ inode 不同不合并：pc 按本段起算", 1, strstr(out, " mod=libgame.so+000000000000c040") != NULL);
    eq("㉒ inode 不同不合并：无映像口径偏移", 0, count_str(out, "+0000000000023040"));
    // ㉔ logd 崩溃缓冲报文：s2a_logdw_path 指临时 dgram socket，逐字节核头与正文（手算期望：
    //    头 11 字节 [0]=4（LOG_ID_CRASH）；正文 [11]=7（FATAL）、"S2Arm\0"、行内容、"\0"；每行一条、空行不发）
    {
        char sp[] = "/tmp/t_caf_logdw_XXXXXX"; int tfd = mkstemp(sp); if (tfd >= 0) { close(tfd); unlink(sp); }
        int rx = socket(AF_UNIX, SOCK_DGRAM, 0);
        struct sockaddr_un a; memset(&a, 0, sizeof a); a.sun_family = AF_UNIX; memcpy(a.sun_path, sp, strlen(sp));
        eq("㉔ 收端 socket 绑定", 0, bind(rx, (struct sockaddr *)&a, sizeof a));
        int rcv = 1 << 16; (void)setsockopt(rx, SOL_SOCKET, SO_RCVBUF, &rcv, sizeof rcv);   // 收端缓冲放大（macOS 缺省 4 KB 放不下三条）
        s2a_logdw_path = sp;
        s2a_crashlog("ab\n\ncd\n", 7);
        unsigned char pk[8192]; ssize_t k;
        k = recv(rx, pk, sizeof pk, MSG_DONTWAIT);
        eq("㉔ 第 1 条长度 = 11 + 1 + 6 + 2 + 1", 21, k);
        eq("㉔ 日志号 4（崩溃缓冲）", 4, k > 0 ? pk[0] : -1);
        eq("㉔ 优先级 7（FATAL）", 7, k > 11 ? pk[11] : -1);
        eq("㉔ 标签 S2Arm 与正文 ab", 0, k == 21 ? memcmp(pk + 12, "S2Arm\0ab\0", 9) : -1);
        k = recv(rx, pk, sizeof pk, MSG_DONTWAIT);
        eq("㉔ 空行不发：第 2 条就是 cd", 0, k == 21 ? memcmp(pk + 12, "S2Arm\0cd\0", 9) : -1);
        eq("㉔ 没有第 3 条", -1, (long long)recv(rx, pk, sizeof pk, MSG_DONTWAIT));
        // ㉕ 长行切段：段长调成 1500（macOS 本地 dgram 单条只收 2 KB），4000 字节一行 → 1500 / 1500 / 1000 三条
        static char big[4000]; memset(big, 'x', sizeof big);
        s2a_logd_chunk = 1500;
        s2a_crashlog(big, sizeof big);
        s2a_logd_chunk = 4000;
        long long lens[4]; for (int i = 0; i < 4; ++i) lens[i] = recv(rx, pk, sizeof pk, MSG_DONTWAIT);
        eq("㉕ 第 1 段 1500", 11 + 1 + 6 + 1500 + 1, lens[0]);
        eq("㉕ 第 2 段 1500", 11 + 1 + 6 + 1500 + 1, lens[1]);
        eq("㉕ 第 3 段 1000", 11 + 1 + 6 + 1000 + 1, lens[2]);
        eq("㉕ 没有第 4 段", -1, lens[3]);
        close(rx); unlink(sp);
        // ㉖ 负对照：写入口不存在（系统没有 logd / 被拒）只静默跳过，不阻塞不崩
        s2a_logdw_path = "/tmp/t_caf_no_such_socket";
        s2a_crashlog("zz\n", 3);
        eq("㉖ 写入口不在：调用返回", 1, 1);
        s2a_logdw_path = "/dev/socket/logdw";
    }
    // ㉗ maps 快照截断（12-03：大款游戏起局 60 秒 maps 近 900 KB，超过 512 KB 上限，libc / 栈 / 游戏代码段都在截断线之后）：
    //    合成 maps = 约 560 KB 填充行 + 末尾 libgame.so 两段（r--p 0x7000000000、r-xp 0x7000001000，文件偏移连续 = 同一映像）。
    //    手算期望：快照满到上限且标截断；fatal 行带 maps=截断 与 mod=libgame.so+0x1040（pc 0x7000001040 − 映像首段 0x7000000000）；
    //    现场行 pc 段打 libgame 那行原文（流式补查），故障地址 0x10 未映射（流式补查）
    {
        char mp[] = "/tmp/t_caf_maps_XXXXXX"; int mfd = mkstemp(mp);
        FILE *mf = fdopen(mfd, "w");
        for (unsigned i = 0; i < 8000; ++i)
            fprintf(mf, "%010llx-%010llx rw-p 00000000 00:00 0                                  [anon:filler]\n",
                    0x1000000000ull + i * 0x2000ull, 0x1000000000ull + i * 0x2000ull + 0x1000ull);
        fprintf(mf, "7000000000-7000001000 r--p 00000000 fd:01 4242                             /data/app/x/lib/arm64/libgame.so\n");
        fprintf(mf, "7000001000-7000003000 r-xp 00001000 fd:01 4242                             /data/app/x/lib/arm64/libgame.so\n");
        fclose(mf);
        s2a_maps_path = mp; s2a_maps_frozen = 0;
        size_t ml2 = s2a_maps_refresh();
        eq("㉗ 快照读满上限", (long long)sizeof s2a_maps_buf, (long long)ml2);
        eq("㉗ 标截断", 1, s2a_maps_trunc);
        emit_line(out, sizeof out, 0x7000001040, 0, 0, s2a_maps_buf, ml2);
        eq("㉗ fatal 行标 maps=截断", 1, count_str(out, " maps=截断"));
        eq("㉗ 截断线之后的模块经流式补查换算回库内偏移", 1, strstr(out, " mod=libgame.so+0000000000001040") != NULL);
        static char sc[4096];
        size_t sn = s2a_android_fatal_scene(sc, sizeof sc, NULL, 0x10, 0x7000001040, s2a_maps_buf, ml2); sc[sn] = 0;
        eq("㉗ 现场行 pc 段 = libgame r-xp 原文（流式补查）", 1,
           strstr(sc, "[s2a] fatal seg pc: 7000001000-7000003000 r-xp 00001000 fd:01 4242") && strstr(sc, "libgame.so（流式补查）\n"));
        eq("㉗ 现场行故障地址未映射（流式补查）", 1, strstr(sc, "[s2a] fatal seg addr: 未映射（流式补查）\n") != NULL);
        unlink(mp);
        s2a_maps_path = "/proc/self/maps"; s2a_maps_trunc = 0; s2a_maps_len = 0;
    }
    // ㉘ 崩溃时寄存器指向的原始内存（reg_raw.inc，三端共用）：先查映射表、再经内核读，期望按手搭的映射表与寄存器直接定——
    //   x1 → 映射表标可读、真可读的一块（不对齐 +5）：打一行，8 个字照写入值；x2 → 真可读、映射表标 ---：不读（映射表先拦）；
    //   x3 → 映射表标可读、实际 PROT_NONE 的页：内核读失败、跳过、进程不崩；x4 → 不在映射表（未映射）：跳过；
    //   x6 → 可读段末尾不足 0x40 字节：跳过；x8 → 模块判定为真：跳过；x9 = 0x20：跳过；sp → 同 x1 起点：写「同 x1」
    {
        static uint64_t blk[8] __attribute__((aligned(64))) = {0x0101, 0x0202, 0x0303, 0x0404, 0x0505, 0x0606, 0x0707, 0xdeadbeefcafef00dull};
        static uint64_t hid[8] __attribute__((aligned(64))) = {1, 2, 3, 4, 5, 6, 7, 8};
        static uint64_t mod[8] __attribute__((aligned(64)));
        uint8_t *np = mmap(NULL, 0x4000, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
        uint64_t A = (uint64_t)(uintptr_t)blk, H = (uint64_t)(uintptr_t)hid, P = (uint64_t)(uintptr_t)np, M = (uint64_t)(uintptr_t)mod;
        int ml = 0;
        ml += snprintf(s2a_maps_buf + ml, sizeof s2a_maps_buf - ml, "%llx-%llx rw-p 00000000 00:00 0 [anon:blk]\n", (unsigned long long)A, (unsigned long long)(A + 0x40));
        ml += snprintf(s2a_maps_buf + ml, sizeof s2a_maps_buf - ml, "%llx-%llx ---p 00000000 00:00 0 [anon:hid]\n", (unsigned long long)H, (unsigned long long)(H + 0x40));
        ml += snprintf(s2a_maps_buf + ml, sizeof s2a_maps_buf - ml, "%llx-%llx r--p 00000000 00:00 0 [anon:liar]\n", (unsigned long long)P, (unsigned long long)(P + 0x4000));
        ml += snprintf(s2a_maps_buf + ml, sizeof s2a_maps_buf - ml, "%llx-%llx rw-p 00000000 00:00 0 [anon:mod]\n", (unsigned long long)M, (unsigned long long)(M + 0x40));
        s2a_maps_len = (size_t)ml; s2a_maps_trunc = 0; s2a_maps_frozen = 1;
        uint64_t x[29] = {0};
        x[1] = A + 5; x[2] = H; x[3] = P + 0x100; x[4] = 0x10000000ull; x[6] = A + 0x20; x[8] = M; x[9] = 0x20;
        s2a_fatal_in_module = t_rr_in_mod; t_rr_mod_addr = M;
        static char rr[S2A_REG_RAW_CAP];
        size_t rn = s2a_reg_raw_fmt(rr, sizeof rr - 1, x, A + 7, s2a_fatal_in_module, s2a_rr_maps_ok, s2a_rr_kread); rr[rn] = 0;
        char want[400];
        snprintf(want, sizeof want, "[s2a] 崩溃时寄存器内存：x1 %#llx 起 %#llx：0000000000000101 0000000000000202 0000000000000303 0000000000000404 0000000000000505 0000000000000606 0000000000000707 deadbeefcafef00d\n",
                 (unsigned long long)(A + 5), (unsigned long long)A);
        eq("㉘ x1 映射表可读：按 8 对齐起点打 8 个字", 1, strstr(rr, want) != NULL);
        eq("㉘ x2 真可读但映射表标 ---：先查映射表、不读", 0, strstr(rr, "x2 ") != NULL);
        eq("㉘ x3 映射表谎报可读的 PROT_NONE 页：内核读失败跳过、不崩", 0, strstr(rr, "x3 ") != NULL);
        eq("㉘ x4 未映射地址：跳过", 0, strstr(rr, "x4 ") != NULL);
        eq("㉘ x6 段尾不足 0x40：跳过", 0, strstr(rr, "x6 ") != NULL);
        eq("㉘ x8 模块地址、x9 小地址：跳过", 0, strstr(rr, "x8 ") != NULL || strstr(rr, "x9 ") != NULL);
        snprintf(want, sizeof want, "[s2a] 崩溃时寄存器内存：sp %#llx 同 x1 起点\n", (unsigned long long)(A + 7));
        eq("㉘ sp 同一起点：只写「同 x1」", 1, strstr(rr, want) != NULL);
        int lines = 0; for (const char *q = rr; (q = strchr(q, '\n')); q++) lines++;
        eq("㉘ 共 2 行", 2, lines);
        // 没有映射表（快照拿不到）：一律不读
        s2a_maps_len = 0; rn = s2a_reg_raw_fmt(rr, sizeof rr - 1, x, A + 7, s2a_fatal_in_module, s2a_rr_maps_ok, s2a_rr_kread);
        eq("㉘ 没有映射表：0 行", 0, (long long)rn);
        // 体积上限：30 个寄存器全指向不同的可读块也不超过 S2A_REG_RAW_CAP
        {
            static uint64_t many[30][8] __attribute__((aligned(64)));
            ml = snprintf(s2a_maps_buf, sizeof s2a_maps_buf, "%llx-%llx rw-p 00000000 00:00 0 [anon:many]\n",
                          (unsigned long long)(uintptr_t)many, (unsigned long long)((uintptr_t)many + sizeof many));
            s2a_maps_len = (size_t)ml;
            uint64_t y[29]; for (int i = 0; i < 29; i++) { many[i][0] = ~0ull; y[i] = (uint64_t)(uintptr_t)many[i]; }
            many[29][0] = ~0ull;
            rn = s2a_reg_raw_fmt(rr, sizeof rr, y, (uint64_t)(uintptr_t)many[29], NULL, s2a_rr_maps_ok, s2a_rr_kread);
            lines = 0; for (size_t i = 0; i < rn; i++) lines += rr[i] == '\n';
            eq("㉘ 30 块全打：30 行", 30, lines);
            eq("㉘ 30 行总长在上限内（不截断）", 1, rn < sizeof rr - 1);
            printf("  ㉘ 30 行最坏体积 %zu 字节（上限 %d）\n", rn, S2A_REG_RAW_CAP);
        }
#if defined(__aarch64__)
        // 经 ucontext 取寄存器（安卓 / 鸿蒙致命路径真用的入口）：x1 指向 blk
        {
            ml = snprintf(s2a_maps_buf, sizeof s2a_maps_buf, "%llx-%llx rw-p 00000000 00:00 0 [anon:blk]\n%llx-%llx ---p 00000000 00:00 0 [anon:hid]\n",
                          (unsigned long long)A, (unsigned long long)(A + 0x40), (unsigned long long)H, (unsigned long long)(H + 0x40));
            s2a_maps_len = (size_t)ml;
            ucontext_t uc; memset(&uc, 0, sizeof uc);
#if defined(__APPLE__)
            static _STRUCT_MCONTEXT64 mc; memset(&mc, 0, sizeof mc); uc.uc_mcontext = &mc; mc.__ss.__x[1] = A; mc.__ss.__x[2] = H; mc.__ss.__sp = 0x20;
#else
            uc.uc_mcontext.regs[1] = A; uc.uc_mcontext.regs[2] = H; uc.uc_mcontext.sp = 0x20;
#endif
            rn = s2a_android_reg_raw(rr, sizeof rr - 1, &uc);
            eq("㉘ 经 ucontext：pc 不在游戏模块（受管空引用等）→ 不打", 0, (long long)rn);
            s2a_fatal_guest_pc = t_rr_any_pc;
            rn = s2a_android_reg_raw(rr, sizeof rr - 1, &uc); rr[rn] = 0; s2a_fatal_guest_pc = NULL;
            snprintf(want, sizeof want, "[s2a] 崩溃时寄存器内存：x1 %#llx 起 %#llx：0000000000000101", (unsigned long long)A, (unsigned long long)A);
            eq("㉘ 经 ucontext：x1 那块打出", 1, strstr(rr, want) != NULL);
            eq("㉘ 经 ucontext：x2 映射表标 --- 不读（致命路径入口也先查映射表）", 0, strstr(rr, "x2 ") != NULL);
        }
#endif
        s2a_fatal_in_module = NULL; s2a_maps_frozen = 0; s2a_maps_len = 0; munmap(np, 0x4000);
    }
    if (bad) { printf("✗ t_crash_android_fatal：%d/%d 项不符\n", bad, n); return 1; }
    printf("✓ t_crash_android_fatal：%d 项全符（fatal 行写出；abort / 空指针写 / 异步 raise / kill 按原信号终止；原处理器链回；链回后本库处置仍在位；同址重复行压制；pc 改写 / SIG_DFL 返回 / 单参 / 掩码替身全覆盖；先装本库 handler 不自环；帧链已知深度 / 坏 x29 / 未映射页 / 16 上限 / maps 读不到降级；裂映像合并回库内偏移 / offset 断与 inode 异不合并全覆盖）\n", n);
    return 0;
}
