// 崩溃现场回溯（runtime/src/crash.c s2a_backtrace）：帧指针链里有坏指针时不能在回溯里二次缺页——二次缺页 = 崩溃处理自己 _exit，后面的现场全丢。
//   期望按手搭的帧链直接定：好链 3 帧打 3 行、返回地址照搭的；第 3 帧在不可读页 → 打前 2 帧、进程活着；第 1 帧就在未映射地址 → 0 行
#include "../src/native.h"
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <pthread.h>
#include <stdatomic.h>
#include <unistd.h>
void s2a_crash_install(void);

module_t *module_of(const void *p) { for (int i = 0; i < g_nmod; i++) if ((const uint8_t *)p >= g_mod[i].base && (const uint8_t *)p < g_mod[i].base + g_mod[i].size) return &g_mod[i]; return NULL; }   // ⑫ 要按假模块认地址；别的用例 g_nmod = 0 时照旧全 NULL
S2A_TEST_MOD_TABLE(64); int g_nmod;   // 装载器的模块表（崩溃原始现场列模块用；本测试不装模块）
// crash.c 取了地址的两个（装载时就要绑定，不能留给动态查找）；回溯路径上不调
int s2a_track_emul_ok(uint64_t a, uint64_t n) { (void)a; (void)n; return 0; }
int s2a_track_store_ok(uint64_t a, uint64_t n) { (void)a; (void)n; return 0; }
// ④ 崩溃路径上会调到的（认领 / 完整报告）：空桩。不配桩时 dyld 在信号处理里懒绑定会死锁
int s2a_far_fault(void *c, uint64_t a, int w) { (void)c; (void)a; (void)w; return 0; }
static void (*g_df_side)(void *);   // ⑩：钩子里先做一件事（模拟「别的线程刚把这页放开」），照旧不认领
int s2a_direct_fault(void *a, int w, void *c) { (void)w; (void)c; if (g_df_side) g_df_side(a); return 0; }
int s2a_track_fault(void *a, int w) { (void)a; (void)w; return 0; }
int s2a_det_watch_fault(uint64_t a, uint64_t b, uint64_t c, uint64_t d) { (void)a; (void)b; (void)c; (void)d; return 0; }
void s2a_touch_thread_init(void) {} void s2a_alias_thread_init(void) {}
void *s2a_tail_map(uint64_t n, int f, int prot) { (void)n; (void)f; (void)prot; return NULL; } void s2a_tail_unmap(void *p, uint64_t n, int f) { (void)p; (void)n; (void)f; }
void s2a_low_holes(uint64_t *t, uint64_t *l) { *t = *l = 0; } void s2a_fd_usage(int *n, uint64_t *s, uint64_t *h) { *n = 0; *s = *h = 0; }
void s2a_lowva_crash_note(void) {} void s2a_vm_low(const char *w) { (void)w; } void s2a_guest_va_report(const char *w) { (void)w; }
void s2a_diag_stamp_report(void) {} void s2a_lockwake_report(void) {} void s2a_svc_count_report(const char *w) { (void)w; }
void s2a_gate_ipc_recent(const char *w) { (void)w; }   // gate.c：崩溃线程最近 IPC（本单测不链 gate.c；缺这个桩崩溃路径调到未解析符号，整组卡到超时）
// ⑤ 用：第二段里拖 200 ms（线程表），让同时崩的另一条线程一定落在第一条还没写完的时候；第二段最后一步写收尾标记，有它 = 第一条的完整报告写到了底
void s2a_thread_dump(void) { usleep(200000); } void s2a_direct_wait_dump(void) {} int s2a_dump_threads(const char *w) { (void)w; return 0; }
void s2a_svc_red_summary(void) { static const char m[] = "[s2a] 报告收尾\n"; ssize_t w = write(g_s2a_logfd, m, sizeof m - 1); (void)w; }
// ⑤ 两条线程到齐再同时读坏地址（macOS 没有 pthread_barrier：原子计数自旋）
static _Atomic int g_gate;
static void gate_wait(void) { atomic_fetch_add(&g_gate, 1); while (atomic_load(&g_gate) < 2) {} }
static void *crash_0x10(void *u) { (void)u; gate_wait(); volatile int *z = (int *)0x10; (void)*z; return NULL; }
static void *crash_0x20(void *u) { (void)u; gate_wait(); volatile int *z = (int *)0x20; (void)*z; return NULL; }
static void *ring_writer(void *u) {   // ⑪：别的线程记的管线也要出现在崩溃线程的行里
    (void)u; s2a_fatal_pipe_note(0x1111111111111111ull, 0x2222222222222222ull, 0); s2a_fatal_pipe_note(0x0102030405060708ull, 0, 1);
    s2a_fatal_pipe_note(0x3333333333333333ull, 0x4444444444444444ull, 0); return NULL; }
static int bad, n;
static void eq(const char *what, long long want, long long got) { n++; if (want != got) { printf("✗ %s：期望 %lld → 真结果 %lld\n", what, want, got); bad++; } }
// 跑一次回溯、日志落临时文件，数「  #」开头的行
static int frames_logged(uint64_t fp, char *out, size_t cap) {
    char path[] = "/tmp/t_crash_XXXXXX"; int fd = mkstemp(path); int was = g_s2a_logfd; g_s2a_logfd = fd;
    s2a_backtrace(fp);
    g_s2a_logfd = was; lseek(fd, 0, SEEK_SET); ssize_t k = read(fd, out, cap - 1); out[k > 0 ? k : 0] = 0; close(fd); unlink(path);
    int c = 0; for (char *p = out; (p = strstr(p, "  #")); p += 3) c++;
    return c;
}
static void *ww_hammer(void *p) { volatile uint64_t *c = p; for (int i = 0; i < 100000; i++) { uint64_t v = *c; *c = v + 1; } return NULL; }   // ⑧：本线程那格反复读改写
static void df_release(void *a) { mprotect((void *)((uintptr_t)a & ~(uintptr_t)0x3fff), 0x4000, PROT_READ | PROT_WRITE); }
int main(void) {
    char log[4096];
    static uint64_t st[64] __attribute__((aligned(16)));   // 手搭帧：每帧 {上一帧 fp, 返回地址}，地址递增（同真栈：调用者帧在高处）
    st[0] = (uint64_t)&st[8];  st[1] = 0x1111;
    st[8] = (uint64_t)&st[16]; st[9] = 0x2222;
    st[16] = 0;                st[17] = 0x3333;
    eq("① 好链 3 帧：打 3 行", 3, frames_logged((uint64_t)&st[0], log, sizeof log));
    eq("① 第 2 行返回地址照搭的", 1, strstr(log, "#1 0x2222") != NULL);
    uint8_t *pg = mmap(NULL, 0x4000, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
    st[8] = (uint64_t)pg + 0x100;   // 第 2 帧（st[8]）的上一帧指针指进不可读页：第 1、2 帧可读，第 3 帧不可读
    eq("② 第 3 帧在不可读页：打前 2 帧后停、不二次缺页", 2, frames_logged((uint64_t)&st[0], log, sizeof log));
    munmap(pg, 0x4000);
    eq("③ 第 1 帧就在已卸掉的地址：0 行", 0, frames_logged((uint64_t)pg + 0x200, log, sizeof log));
    // ⑥ 指令原文（#368）：手写 5 个指令字，取中间那条前 2 后 2 → 原样 5 个、中间带 [ ]；地址在不可读页 → 「读不到」、不二次缺页
    { void s2a_code_words(uint64_t, int, int, char *, size_t); static uint32_t code[5] = {0xd503201f, 0xaa0003e1, 0xf9000c1f, 0x94000002, 0xd65f03c0};
      char w[256]; s2a_code_words((uint64_t)&code[2], 2, 2, w, sizeof w);
      eq("⑥ 指令原文照写、中间那条带括号", 1, strcmp(w, "d503201f aa0003e1 [f9000c1f] 94000002 d65f03c0") == 0);
      uint8_t *np = mmap(NULL, 0x4000, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
      s2a_code_words((uint64_t)np + 0x100, 2, 2, w, sizeof w); eq("⑥ 不可读页：读不到", 1, strcmp(w, "读不到") == 0); munmap(np, 0x4000); }
    // ⑦ 调用点 → 被调的是谁（诊断#59429a：崩在刚调完的函数返回值上，要知道 bl 进的是哪个导入）：手搭一个模块——
    //   site 处 bl 到 PLT 桩（adrp x16 / ldr x17, [x16, #o]），桩指向 GOT 槽，JMPREL 里一条 r_offset = 槽、符号名 nnTestImport。
    //   槽放在桩前 4 页（adrp 页数为负）。期望按构造：目标 = 桩地址、槽 = 构造的槽地址、名字 = nnTestImport；不是 bl → 0；bl 进普通代码 → 槽 0、目标照算
    { uint64_t s2a_call_target(uint64_t, uint64_t *); const char *s2a_import_name(uint64_t);
      uint8_t *img = mmap(NULL, 0x8000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
      uint64_t site = (uint64_t)img + 0x100, stub = (uint64_t)img + 0x5000, slot = (uint64_t)img + 0x1008, plain = (uint64_t)img + 0x200;
      int64_t pg = -4;   // (slot 页 − stub 页) / 4096：0x1000 − 0x5000
      *(uint32_t *)site = 0x94000000u | (uint32_t)(((stub - site) / 4) & 0x3FFFFFF);
      *(uint32_t *)(site + 4) = 0x94000000u | (uint32_t)(((plain - (site + 4)) / 4) & 0x3FFFFFF);
      *(uint32_t *)(site + 8) = 0xf9400c00u;   // ldr x0, [x0, #0x18]：不是 bl
      *(uint32_t *)stub = 0x90000010u | (uint32_t)((pg & 3) << 29) | (uint32_t)(((pg >> 2) & 0x7FFFF) << 5);
      *(uint32_t *)(stub + 4) = 0xF9400000u | (uint32_t)((0x008 / 8) << 10) | (16u << 5) | 17u;
      static Elf64_Sym sym[2]; static const char str[] = "\0nnTestImport";
      sym[1].st_name = 1;
      Elf64_Rela *rel = (Elf64_Rela *)(img + 0x6000); rel[0] = (Elf64_Rela){.r_offset = 0x1008, .r_info = ((uint64_t)1 << 32) | 1026, .r_addend = 0};
      static Elf64_Dyn dyn[3]; dyn[0] = (Elf64_Dyn){23, {.d_ptr = 0x6000}}; dyn[1] = (Elf64_Dyn){2, {.d_val = sizeof(Elf64_Rela)}}; dyn[2] = (Elf64_Dyn){0, {0}};
      memset(&g_mod[0], 0, sizeof g_mod[0]); memcpy(g_mod[0].name, "main", 5); g_mod[0].base = img; g_mod[0].size = 0x8000;
      g_mod[0].dyn = dyn; g_mod[0].symtab = sym; g_mod[0].strtab = str; g_nmod = 1;
      uint64_t got = 1, t = s2a_call_target(site, &got);
      eq("⑦ bl 进 PLT 桩：目标 = 桩地址", (long long)stub, (long long)t);
      eq("⑦ 桩的 GOT 槽（adrp 负页数）= 构造的槽", (long long)slot, (long long)got);
      const char *nm = s2a_import_name(got);
      eq("⑦ 槽 → 导入名 nnTestImport", 1, nm && strcmp(nm, "nnTestImport") == 0);
      eq("⑦ 不在重定位表里的槽 → NULL", 1, s2a_import_name(slot + 8) == NULL);
      t = s2a_call_target(site + 4, &got);
      eq("⑦ bl 进普通代码：目标照算", (long long)plain, (long long)t); eq("⑦ bl 进普通代码：没有槽", 0, (long long)got);
      eq("⑦ 不是 bl → 0", 0, (long long)s2a_call_target(site + 8, &got));
      g_nmod = 0; munmap(img, 0x8000); }
    // ⑫ 虚调用的被调函数（诊断#cfe5e1：空指针是 blr 虚调用的返回值，要带回被调函数的原文）：手写「ldr x8, [x22] / ldr x8, [x8, #0x30] / blr x8」，
    //   x22 指向对象、对象首字指向虚表、虚表 +0x30 放一个函数地址。期望按构造：目标 = 那个地址、基址寄存器 22、槽偏移 0x30；
    //   基址是 x9（调用后不保值）→ 0；blr 前最后一次写 x8 不是取槽（mov x8, x0）→ 0；site 不是 blr → 0
    { uint64_t s2a_vcall_target(uint64_t, const uint64_t *, int *, uint64_t *);
      static uint32_t vc[8] = {0xd503201f, 0xd503201f, 0xd503201f, 0xd503201f, 0xd503201f, 0xf94002c8, 0xf9401908, 0xd63f0100};
      static uint64_t vtab[8], obj[2]; vtab[6] = 0x123456789aull; obj[0] = (uint64_t)vtab;
      uint64_t x[31] = {0}; x[22] = (uint64_t)obj; x[9] = (uint64_t)obj; int b = -1; uint64_t o = 0;
      eq("⑫ 虚调用目标 = 虚表 +0x30 那一格", 0x123456789all, (long long)s2a_vcall_target((uint64_t)&vc[7], x, &b, &o));
      eq("⑫ 基址寄存器 x22", 22, b); eq("⑫ 槽偏移 0x30", 0x30, (long long)o);
      vc[5] = 0xf9400128;   // ldr x8, [x9]
      eq("⑫ 基址 x9 不保值 → 0", 0, (long long)s2a_vcall_target((uint64_t)&vc[7], x, NULL, NULL));
      vc[5] = 0xf94002c8; vc[6] = 0xaa0003e8;   // mov x8, x0
      eq("⑫ 最后写 x8 的不是取槽 → 0", 0, (long long)s2a_vcall_target((uint64_t)&vc[7], x, NULL, NULL));
      vc[6] = 0xf9401908;
      eq("⑫ site 不是 blr → 0", 0, (long long)s2a_vcall_target((uint64_t)&vc[6], x, NULL, NULL)); }
    // ④ 两段式：子进程装崩溃处理后读空指针。期望第一段（只用 write）原始现场行（信号 0xb）、寄存器行、帧链行都在，
    //   且排在第二段完整报告（「CRASH 信号」行）之前
    { char path[] = "/tmp/t_crash_raw_XXXXXX"; int fd = mkstemp(path);
      pid_t c = fork();
      if (c == 0) { g_s2a_logfd = fd; s2a_crash_install(); volatile int *z = NULL; (void)*z; _exit(0); }
      int ws = 0; waitpid(c, &ws, 0);
      char out[8192]; lseek(fd, 0, SEEK_SET); ssize_t k = read(fd, out, sizeof out - 1); out[k > 0 ? k : 0] = 0; close(fd); unlink(path);
      eq("④ 子进程没正常退出（崩了）", 1, !(WIFEXITED(ws) && WEXITSTATUS(ws) == 0));
      eq("④ 原始现场行（信号 SIGSEGV = 0xb）", 1, strstr(out, "崩溃原始现场 信号 000000000000000b") != NULL);
      eq("④ 寄存器行、帧链行都在", 1, strstr(out, "[s2a]   x 0") != NULL && strstr(out, "[s2a]   帧链") != NULL);
      char *raw = strstr(out, "崩溃原始现场"), *rich = strstr(out, "CRASH 信号");
      eq("④ 第一段在第二段之前", 1, raw && rich && raw < rich);
      eq("④ 还没记过管线：原始现场行不带 recent=", 0, strstr(out, " recent=") != NULL);
      // 11-21 宿主代执行记录：完整报告里有这一段；装崩溃处理时这条线程已分配记录区、读空指针不走任何代执行 → 「本线程 0 次」
      eq("④ 完整报告带宿主代执行记录（本线程 0 次）", 1, strstr(out, "宿主代执行记录：本线程 0 次") != NULL);
      eq("④ pc 不是空地址：不打「跳到空地址」", 0, strstr(out, "跳到空地址") != NULL); }
    // ⑤ 两条线程同时崩（1-2-Switch 10-29：第二条崩的线程直接 _exit 整个进程，第一条的现场写到一半，host.log 断在行中间、rc=138）：
    //   子进程两条线程过同一屏障后各读一个坏地址（0x10 / 0x20）。期望两份原始现场都在、第一条的完整报告写到收尾、没有被插断的行、
    //   最后被 SIGSEGV 结束（#141：现场写完重抛默认处置，让 macOS / iOS 出系统崩溃报告；原先 _exit(139) 是正常退出）
    { char path[] = "/tmp/t_crash_two_XXXXXX"; int fd = mkstemp(path);
      pid_t c = fork();
      if (c == 0) {
          g_s2a_logfd = fd; s2a_crash_install();
          static void *(*const crash_at[2])(void *) = {crash_0x10, crash_0x20};
          pthread_t t[2]; for (int i = 0; i < 2; i++) pthread_create(&t[i], NULL, crash_at[i], NULL);
          for (int i = 0; i < 2; i++) pthread_join(t[i], NULL);
          _exit(0);
      }
      int ws = 0; waitpid(c, &ws, 0);
      static char out[65536]; lseek(fd, 0, SEEK_SET); ssize_t k = read(fd, out, sizeof out - 1); out[k > 0 ? k : 0] = 0; close(fd); unlink(path);
      eq("⑤ 现场写完后按默认处置重抛：子进程被 SIGSEGV 结束（系统出崩溃报告）", SIGSEGV, WIFSIGNALED(ws) ? WTERMSIG(ws) : -1);
      eq("⑤ 地址 0x10 那条线程的原始现场在", 1, strstr(out, " 地址 0000000000000010") != NULL);
      eq("⑤ 地址 0x20 那条线程的原始现场在", 1, strstr(out, " 地址 0000000000000020") != NULL);
      int chains = 0; for (char *q = out; (q = strstr(q, "[s2a]   帧链")); q++) chains++;
      eq("⑤ 两条帧链行", 2, chains);
      eq("⑤ 先崩那条的完整报告写到收尾", 1, strstr(out, "[s2a] 报告收尾") != NULL);
      int torn = 0; for (char *l = out; *l; ) { char *e = strchr(l, '\n'); if (!e) { torn++; break; }
          char *a = strstr(l, "[s2a]"); if (a && a < e) { char *b2 = strstr(a + 5, "[s2a]"); if (b2 && b2 < e) torn++; } l = e + 1; }
      eq("⑤ 没有被另一条线程插断的行（一行里两个 [s2a]、或末行没写完）", 0, torn); }
    // ⑥ 出事那块内存（#523 / #815：SIGBUS 只有地址，看不出是只读还是没映射）：子进程往自己设成只读的匿名页写。
    //   期望按构造写死：写（ESR WnR）、落在映射块、当前 r-- / 最大 rwx（匿名映射的最大权限）；块起点就是那一页
    { char path[] = "/tmp/t_crash_ro_XXXXXX"; int fd = mkstemp(path);
      volatile uint8_t *ro = mmap(NULL, 0x4000, PROT_READ, MAP_PRIVATE | MAP_ANON, -1, 0);
      pid_t c = fork();
      if (c == 0) { g_s2a_logfd = fd; s2a_crash_install(); ro[0x10] = 1; _exit(0); }
      int ws = 0; waitpid(c, &ws, 0);
      static char out[65536]; lseek(fd, 0, SEEK_SET); ssize_t k = read(fd, out, sizeof out - 1); out[k > 0 ? k : 0] = 0; close(fd); unlink(path);
      char want[96]; snprintf(want, sizeof want, "出事那块内存：写 %#llx", (unsigned long long)(uintptr_t)(ro + 0x10));
      char blk[64]; snprintf(blk, sizeof blk, "[%#llx, %#llx)", (unsigned long long)(uintptr_t)ro, (unsigned long long)(uintptr_t)(ro + 0x4000));
      eq("⑥ 写只读页：子进程崩了", 1, !(WIFEXITED(ws) && WEXITSTATUS(ws) == 0));
      eq("⑥ 出事那块内存行：写、地址照写的", 1, strstr(out, want) != NULL);
      eq("⑥ 落在映射块、块起止就是那一页", 1, strstr(out, "落在映射块") != NULL && strstr(out, blk) != NULL);
      eq("⑥ 权限 当前 r-- / 最大 rwx", 1, strstr(out, "权限 当前 r-- / 最大 rwx") != NULL);
      munmap((void *)ro, 0x4000); }
    // ⑦ 写监视（S2A_WRITE_WATCH，#016fde）：子进程对一块可写页里 +0x40 起 16 字节设监视，装好后：写区间内（+0x48）、写同页区间外（+0x200）、
    //   等后台重新设只读后再写区间内（+0x40）。期望按构造写死：三次写都真写进去（子进程核对后退 0，不崩）；区间内两次各记一行（第 1、2 次，
    //   写的地址照写），区间外那次不记；没有第 3 次。反证：crash.c ww_fault 去掉「同线程同 pc 同地址 = 重执行」那一判 → ⑦b 红（第 2 次记成重执行、多出第 3 次）
    { char path[] = "/tmp/t_crash_ww_XXXXXX"; int fd = mkstemp(path);
      volatile uint64_t *pg = mmap(NULL, 0x4000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
      char env[64]; snprintf(env, sizeof env, "%llx:16", (unsigned long long)(uintptr_t)(pg + 8));
      pid_t c = fork();
      if (c == 0) {
          g_s2a_logfd = fd; setenv("S2A_WRITE_WATCH", env, 1); s2a_crash_install();
          int s2a_ww_armed(int);   // 每次写之前等后台把页重新设只读（按事件，30 秒兜底），不睡固定时长
          for (int i = 0; i < 30000 && s2a_ww_armed(0) != 1; i++) usleep(1000); pg[9] = 0x1111;
          for (int i = 0; i < 30000 && s2a_ww_armed(0) != 1; i++) usleep(1000); pg[0x40] = 0x2222;
          for (int i = 0; i < 30000 && s2a_ww_armed(0) != 1; i++) usleep(1000); pg[8] = 0x3333;
          _exit(pg[9] == 0x1111 && pg[0x40] == 0x2222 && pg[8] == 0x3333 ? 0 : 3);   // 不再睡 20 ms 等日志：记次那行在缺页处理里同步写完才放开重执行，「已设只读」那行在 armed 置 1 之前写
      }
      int ws = 0; waitpid(c, &ws, 0);
      static char out[65536]; lseek(fd, 0, SEEK_SET); ssize_t k = read(fd, out, sizeof out - 1); out[k > 0 ? k : 0] = 0; close(fd); unlink(path);
      char w1[96], w2[96]; snprintf(w1, sizeof w1, "第 1 次被写：写 %#llx", (unsigned long long)(uintptr_t)(pg + 9)); snprintf(w2, sizeof w2, "第 2 次被写：写 %#llx", (unsigned long long)(uintptr_t)(pg + 8));
      eq("⑦ 写监视：三次写都写进去、子进程正常退出", 1, WIFEXITED(ws) && WEXITSTATUS(ws) == 0);
      eq("⑦ 页设只读那一行", 1, strstr(out, "所在页已设只读") != NULL);
      eq("⑦ 区间内第 1 次（+0x48）记下", 1, strstr(out, w1) != NULL);
      eq("⑦ 区间内第 2 次（重新设只读后 +0x40）记下", 1, strstr(out, w2) != NULL);
      eq("⑦ 区间外那次不记、没有第 3 次", 1, strstr(out, "第 3 次被写") == NULL);
      munmap((void *)pg, 0x4000); }
    // ⑦b 同 ⑦，注入「放开后这条写还没重执行、后台已重新设只读」（g_ww_test_hold，只一次）：门禁整套并发、负载 50 时 ⑦ 出现过「第 3 次被写」。
    //   期望同 ⑦（按构造写死）：三次写都进去；区间内两次各记一行；那次被打回的重执行不算新的一次 → 没有第 3 次
    { char path[] = "/tmp/t_crash_ww3_XXXXXX"; int fd = mkstemp(path);
      volatile uint64_t *pg = mmap(NULL, 0x4000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
      char env[64]; snprintf(env, sizeof env, "%llx:16", (unsigned long long)(uintptr_t)(pg + 8));
      pid_t c = fork();
      if (c == 0) {
          extern _Atomic int g_ww_test_hold;
          g_s2a_logfd = fd; setenv("S2A_WRITE_WATCH", env, 1); s2a_crash_install(); atomic_store(&g_ww_test_hold, 1);
          int s2a_ww_armed(int);
          for (int i = 0; i < 30000 && s2a_ww_armed(0) != 1; i++) usleep(1000); pg[9] = 0x1111;
          for (int i = 0; i < 30000 && s2a_ww_armed(0) != 1; i++) usleep(1000); pg[0x40] = 0x2222;
          for (int i = 0; i < 30000 && s2a_ww_armed(0) != 1; i++) usleep(1000); pg[8] = 0x3333;
          _exit(pg[9] == 0x1111 && pg[0x40] == 0x2222 && pg[8] == 0x3333 && atomic_load(&g_ww_test_hold) == 0 ? 0 : 3);
      }
      int ws = 0; waitpid(c, &ws, 0);
      static char out[65536]; lseek(fd, 0, SEEK_SET); ssize_t k = read(fd, out, sizeof out - 1); out[k > 0 ? k : 0] = 0; close(fd); unlink(path);
      char w1[96], w2[96]; snprintf(w1, sizeof w1, "第 1 次被写：写 %#llx", (unsigned long long)(uintptr_t)(pg + 9)); snprintf(w2, sizeof w2, "第 2 次被写：写 %#llx", (unsigned long long)(uintptr_t)(pg + 8));
      eq("⑦b 注入重执行前已重新设只读：三次写都进去、注入用掉、子进程正常退出", 1, WIFEXITED(ws) && WEXITSTATUS(ws) == 0);
      eq("⑦b 区间内第 1 次（+0x48）记下", 1, strstr(out, w1) != NULL);
      eq("⑦b 区间内第 2 次是 +0x40 那次（被打回的重执行不算）", 1, strstr(out, w2) != NULL);
      eq("⑦b 没有第 3 次", 1, strstr(out, "第 3 次被写") == NULL);
      munmap((void *)pg, 0x4000); }
    // ⑧ 写监视下多线程同时写同一页（区间外）：期望不崩、所有写都进去（iPhone 实测：两条线程同时缺页，后到的那条看到标记已清就落进崩溃路径）。
    //   8 条线程各往同页区间外自己那格写 10 万次、监视线程同时反复重新设只读；期望按构造：子进程正常退出、每格 = 100000
    { char path[] = "/tmp/t_crash_ww2_XXXXXX"; int fd = mkstemp(path);
      volatile uint64_t *pg = mmap(NULL, 0x4000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
      char env[64]; snprintf(env, sizeof env, "%llx:8", (unsigned long long)(uintptr_t)(pg + 0x700));
      pid_t c = fork();
      if (c == 0) {
          g_s2a_logfd = fd; setenv("S2A_WRITE_WATCH", env, 1); s2a_crash_install(); usleep(50000);
          pthread_t th[8];
          for (long i = 0; i < 8; i++) pthread_create(&th[i], NULL, ww_hammer, (void *)(pg + 16 * i));
          for (int i = 0; i < 8; i++) pthread_join(th[i], NULL);
          int ok = 1; for (int i = 0; i < 8; i++) ok &= pg[16 * i] == 100000; _exit(ok ? 0 : 3);
      }
      int ws = 0; waitpid(c, &ws, 0); close(fd); unlink(path);
      eq("⑧ 写监视下 8 线程同页并发写：不崩、每格都写满 100000", 1, WIFEXITED(ws) && WEXITSTATUS(ws) == 0);
      munmap((void *)pg, 0x4000); }
    // ⑨ 崩溃落点（11-15，crash_where_note）：本单测 module_of 恒为空 = pc / lr 都不在游戏模块 → 文档根下 crash_where 写 host；
    //   作业层 / iOS 据此「宿主自己崩第一次不关补丁」。期望按构造写死
    { char dir[] = "/tmp/t_crash_where_XXXXXX"; if (!mkdtemp(dir)) return 1;
      char path[] = "/tmp/t_crash_w_XXXXXX"; int fd = mkstemp(path);
      pid_t c = fork();
      if (c == 0) { setenv("S2A_DOCS", dir, 1); g_s2a_logfd = fd; s2a_crash_install(); *(volatile int *)0x30 = 1; _exit(0); }
      int ws = 0; waitpid(c, &ws, 0); close(fd); unlink(path);
      char wp[300], got[16] = {0}; snprintf(wp, sizeof wp, "%s/crash_where", dir);
      FILE *f = fopen(wp, "r"); if (f) { if (!fgets(got, sizeof got, f)) got[0] = 0; fclose(f); unlink(wp); } rmdir(dir);
      eq("⑨ 宿主代码里崩：crash_where = host", 1, !strcmp(got, "host\n")); }
    // ⑩ 过期权限缺页（SIGBUS 写权限族 D-EKTW / D-ATFZ / D-QM9S / D-2V3R）：子进程往只读页写；缺页钩子里先把这页放成可写、照旧不认领
    //   （= 处理晚了一步，别的线程已把页放开、摘了登记）。期望按构造写死：重执行后写成功、子进程核对写进的值后退 0。改前：钩子没认领 → 崩
    { char path[] = "/tmp/t_crash_stale_XXXXXX"; int fd = mkstemp(path);
      volatile uint8_t *ro = mmap(NULL, 0x4000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0); ro[0] = 1; mprotect((void *)ro, 0x4000, PROT_READ);   // 先写一次装进页表，再设只读：之后的写是权限错（ESR DFSC 0x0F，同真机现场）
      pid_t c = fork();
      if (c == 0) { g_s2a_logfd = fd; s2a_crash_install(); g_df_side = df_release; ro[0x20] = 0x5a; _exit(ro[0x20] == 0x5a ? 0 : 3); }
      int ws = 0; waitpid(c, &ws, 0); close(fd); unlink(path);
      eq("⑩ 页已被放开、钩子没认领：重执行后写成功（子进程退 0）", 1, WIFEXITED(ws) && WEXITSTATUS(ws) == 0);
      munmap((void *)ro, 0x4000); }
    // ⑪ 最近绑定的管线环（runtime/src/fatal_pipe_ring.inc，苹果接在崩溃原始现场第一行尾）：子进程里另一条线程记 3 笔（图形、计算、图形）后主线程读空指针。
    //   期望按记法手算写死：新在前，图形「vs:fs」、计算「cs<键>」，16 位十六进制；行尾就是它（之后紧跟换行）
    { char path[] = "/tmp/t_crash_ring_XXXXXX"; int fd = mkstemp(path);
      pid_t c = fork();
      if (c == 0) { g_s2a_logfd = fd; s2a_crash_install(); pthread_t t; pthread_create(&t, NULL, ring_writer, NULL); pthread_join(t, NULL);
                    volatile int *z = NULL; (void)*z; _exit(0); }
      int ws = 0; waitpid(c, &ws, 0);
      char out[8192]; lseek(fd, 0, SEEK_SET); ssize_t k = read(fd, out, sizeof out - 1); out[k > 0 ? k : 0] = 0; close(fd); unlink(path);
      const char *raw = strstr(out, "崩溃原始现场 信号"), *eol = raw ? strchr(raw, '\n') : NULL;
      static const char want[] = " recent=3333333333333333:4444444444444444,cs0102030405060708,1111111111111111:2222222222222222\n";
      eq("⑪ 原始现场第一行尾 = 最近 3 笔管线（新在前）", 1, raw && eol && eol + 1 - raw >= (long)sizeof want - 1 && !memcmp(eol + 1 - (sizeof want - 1), want, sizeof want - 1)); }
    // ⑫ 跳到空地址（D-CHDX：宿主调 SDK 入口 → 导入跳板进游戏代码 → 按空函数指针 br 到 0，pc 0、lr 在宿主）：子进程搭假模块 subsdk0
    //   （+0x1008 是 JMPREL 里名为 nnTestImport 的导入槽，+0x2000 起 12 条 nop），x16 = 槽、x17 = +0x2000、x9 = +0x3000，x8 = 0 后 br x8。
    //   期望按构造：x16 行带槽名、x17 处 12 条 nop（首条加 [ ]）、x9 落在模块 +0x3000；pc 非空的普通崩溃不打这几行（④ 已核）
    { char path[] = "/tmp/t_crash_null_XXXXXX"; int fd = mkstemp(path);
      pid_t c = fork();
      if (c == 0) {
          uint8_t *img = mmap(NULL, 0x8000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
          for (int i = 0; i < 12; i++) ((uint32_t *)(img + 0x2000))[i] = 0xd503201fu;
          static Elf64_Sym sym[2]; static const char str[] = "\0nnTestImport"; sym[1].st_name = 1;
          Elf64_Rela *rel = (Elf64_Rela *)(img + 0x6000); rel[0] = (Elf64_Rela){.r_offset = 0x1008, .r_info = ((uint64_t)1 << 32) | 1026, .r_addend = 0};
          static Elf64_Dyn dyn[3]; dyn[0] = (Elf64_Dyn){23, {.d_ptr = 0x6000}}; dyn[1] = (Elf64_Dyn){2, {.d_val = sizeof(Elf64_Rela)}}; dyn[2] = (Elf64_Dyn){0, {0}};
          memset(&g_mod[0], 0, sizeof g_mod[0]); memcpy(g_mod[0].name, "subsdk0", 8); g_mod[0].base = img; g_mod[0].size = 0x8000; g_mod[0].patch_off = 0x8000;   // 补丁区在映像尾外：模块内偏移不标「补丁区」
          g_mod[0].dyn = dyn; g_mod[0].symtab = sym; g_mod[0].strtab = str; g_nmod = 1;
          g_s2a_logfd = fd; s2a_crash_install();
          register uint64_t r16 __asm__("x16") = (uint64_t)img + 0x1008, r17 __asm__("x17") = (uint64_t)img + 0x2000, r9 __asm__("x9") = (uint64_t)img + 0x3000;
          __asm__ volatile("mov x8, xzr\n br x8" :: "r"(r16), "r"(r17), "r"(r9) : "x8", "memory");
          _exit(0); }
      int ws = 0; waitpid(c, &ws, 0);
      char out[16384]; lseek(fd, 0, SEEK_SET); ssize_t k = read(fd, out, sizeof out - 1); out[k > 0 ? k : 0] = 0; close(fd); unlink(path);
      eq("⑫ 子进程崩了", 1, !(WIFEXITED(ws) && WEXITSTATUS(ws) == 0));
      const char *l16 = strstr(out, "跳到空地址：x16 = subsdk0+0x1008"), *e16 = l16 ? strchr(l16, '\n') : NULL;
      eq("⑫ x16 行：模块+偏移 + 导入槽名 nnTestImport", 1, l16 && e16 && memmem(l16, (size_t)(e16 - l16), "导入槽 nnTestImport", strlen("导入槽 nnTestImport")) != NULL);
      eq("⑫ x17 处 12 条指令（首条 [ ]）", 1, strstr(out, "跳到空地址：x17 处 subsdk0+0x2000 起 12 条指令：[d503201f] d503201f d503201f d503201f d503201f d503201f d503201f d503201f d503201f d503201f d503201f d503201f\n") != NULL);
      eq("⑫ 落在模块的寄存器里有 x9 = subsdk0+0x3000", 1, strstr(out, " x9=subsdk0+0x3000") != NULL); }
    // ⑬ 崩溃时寄存器指向的原始内存（s2a_reg_raw）：期望按手搭的寄存器直接定——
    //   x1 指向堆上一块（不对齐 +3）→ 打一行，起点按 8 对齐、8 个字照写入值；x2 = 同一块对齐起点 → 「同 x1」；x5 指向不可读页 → 不打；
    //   x0 = 0x10（小于 0x10000）→ 不打；x7 落在假模块里 → 不打；sp 指向另一块 → 打 sp 行
    { void s2a_reg_raw(const uint64_t x[29], uint64_t sp);
      static uint64_t blk[8] __attribute__((aligned(8))) = {0x1111111111111111ull, 0x2222, 0x3333, 0x4444, 0x5555, 0x6666, 0x7777, 0x8888};
      static uint64_t stk[8] __attribute__((aligned(8))) = {0xaaaa, 0xbbbb, 0xcccc, 0xdddd, 0xeeee, 0xffff, 0x1234, 0x5678};
      static uint8_t fake_mod[64];
      uint8_t *np = mmap(NULL, 0x4000, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
      uint64_t x[29] = {0}; x[0] = 0x10; x[1] = (uint64_t)&blk[0] + 3; x[2] = (uint64_t)&blk[0]; x[5] = (uint64_t)np + 0x20; x[7] = (uint64_t)&fake_mod[8];
      memset(&g_mod[0], 0, sizeof g_mod[0]); memcpy(g_mod[0].name, "main", 5); g_mod[0].base = fake_mod; g_mod[0].size = sizeof fake_mod; g_nmod = 1;
      char path[] = "/tmp/t_crash_XXXXXX"; int fd = mkstemp(path), was = g_s2a_logfd; g_s2a_logfd = fd;
      s2a_reg_raw(x, (uint64_t)&stk[0]);
      g_s2a_logfd = was; g_nmod = 0; munmap(np, 0x4000);
      char out[4096]; lseek(fd, 0, SEEK_SET); ssize_t k = read(fd, out, sizeof out - 1); out[k > 0 ? k : 0] = 0; close(fd); unlink(path);
      char want[400];
      snprintf(want, sizeof want, "x1 %#llx 起 %#llx：1111111111111111 0000000000002222 0000000000003333 0000000000004444 0000000000005555 0000000000006666 0000000000007777 0000000000008888",
               (unsigned long long)x[1], (unsigned long long)x[2]);
      eq("⑬ x1 不对齐：按 8 对齐起点打 8 个字", 1, strstr(out, want) != NULL);
      snprintf(want, sizeof want, "x2 %#llx 同 x1 起点", (unsigned long long)x[2]);
      eq("⑬ x2 同一起点：只写「同 x1」", 1, strstr(out, want) != NULL);
      snprintf(want, sizeof want, "sp %#llx 起 %#llx：000000000000aaaa 000000000000bbbb", (unsigned long long)(uint64_t)&stk[0], (unsigned long long)(uint64_t)&stk[0]);
      eq("⑬ sp 指向的那块也打", 1, strstr(out, want) != NULL);
      eq("⑬ 不可读页 x5、小地址 x0、模块里 x7 不打", 0, strstr(out, "x5 ") != NULL || strstr(out, "x0 ") != NULL || strstr(out, "x7 ") != NULL);
      int lines = 0; for (char *p = out; (p = strstr(p, "崩溃时寄存器内存：")); p++) lines++;
      eq("⑬ 共 3 行（x1、x2 同、sp）", 3, lines); }
    if (bad) { printf("✗ t_crash：%d/%d 项不符\n", bad, n); return 1; }
    printf("✓ t_crash：%d 项崩溃现场全符（回溯好链、坏指针不二次缺页、未映射起点、两段式第一段先落盘、两线程同时崩两份现场都在、调用点反查导入名、崩溃行带最近绑定管线）\n", n);
    return 0;
}
