// 回放层的平台接口：换操作系统就要重写的东西只从这里进入回放核心与 Vulkan 后端（docs/设计_Vulkan回放层重搭.md §2）。
// 安卓实现在 android/native/gfx_plat/；鸿蒙实现由鸿蒙侧提供。本头不出现任何图形 API 类型与平台类型；
// 与 Vulkan 有关的平台入口（窗口 → 表面）在 nvn_plat_vk.h，只有 Vulkan 后端 include 它。
// 显示节拍源已有独立接口 graphics/nvn/gfx/nvn/nvn_vsync.h，不在这里重复。
#pragma once
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NVN_PLAT_API_VERSION 2   // 改签名或语义 +1，各平台实现同批改

enum { NVN_PLAT_LOG_INFO = 0, NVN_PLAT_LOG_WARN = 1, NVN_PLAT_LOG_RED = 2 };
// 一行日志。cls：类别（"replay" / "gpu" / "unimpl" …），text：不带换行。线程：任意。
// 安卓 → logcat，鸿蒙 → hilog；RED 级同时进各平台的红行通道（玩家诊断包收它）。
void nvn_plat_log(int level, const char *cls, const char *text);

// 调试开关的唯一入口：没设置返回 dflt。name 不带平台前缀（安卓实现读 debug.s2a.<name>）。线程：任意。
// 回放核心与后端不许直接读系统属性或环境变量。
int nvn_plat_flag(const char *name, int dflt);
// 计算管线预热（nvk_compute_warm）与首次预热（nvk_first_warm：建驱动编译超过 1 秒的计算管线在首帧前建完，加载页显示进度）的缺省值：
//   鸿蒙缺省开（11-30 真机 Maleoon 916：游戏里两次 7–8 秒的冻没了，代价是首装 / 更新后第一次首帧多等约 16 秒，产品上 11-29 定可以接受）；
//   安卓：计算管线预热保持 S2Arm 原值开（97f553c3b 默认启用计算预热）；首次预热安卓宿主还没有加载页、也没有它自己的读数，缺省关。两个开关都可以照旧按 debug.s2a.<名字> 改。
#if defined(__OHOS__)
#define NVK_COMPUTE_WARM_DEFAULT 1
#define NVK_FIRST_WARM_DEFAULT 1
#else
#define NVK_COMPUTE_WARM_DEFAULT 1
#define NVK_FIRST_WARM_DEFAULT 0
#endif
// 预热建造线程数（nvk_warm_threads，android/native/nvn/nvn_warm.c）：鸿蒙缺省 0 = 自动（核数 − 2；12-02 定），其余平台 1 条（没有读数）。
// 首帧门（nvk_first_warm 开时）等的前排图形管线条数（nvk_warm_gate_n，按首用次序）与上限（nvk_warm_gate_ms）：
//   12-02 真机局里首用现建、和种子一致只是没轮到的约 847 条，前排取 2048 留余量；上限 60 秒（产品定过首次进游戏多等可以接受，到点照常进、剩下的后台建）。
#if defined(__OHOS__)
#define NVK_WARM_THREADS_DEFAULT 0
#else
#define NVK_WARM_THREADS_DEFAULT 1
#endif
#define NVK_WARM_GATE_N_DEFAULT 2048
// 预热里同时在建的计算管线条数上限（nvk_warm_compute_par，nvn_warm.c；0 = 不限）：缺省不限，各平台一样。
//   来历：12-02 f2c-wp2 16 条线程开头一起建计算 / 贵管线，头两个 5 秒窗只建完 1 条和 17 条，鸿蒙曾限 2。
//   12-02 f2c-allon12h 起首帧门要等全部计算配方（不只贵的），限 2 时贵的两条照样 8.1 / 14.4 秒（同时在建只有 1–3 条），
//   其余计算 15–25 秒才建完 57 条，门会被这条串行队列拉长；贵的已由「贵计算窗口」护着（窗口里其余活 ≤ 2 项），不再靠这个上限。
//   并发安全：后端建计算管线（backend_vulkan.c cpipe_build）只碰本条私有对象、布局表（g_dlay_mu 下）与 VkPipelineCache；
//   缓存建时不设 EXTERNALLY_SYNCHRONIZED（plc_open），按规范由驱动内部同步，同一缓存可多线程同时建（图形管线早就这么并发建）。
#define NVK_WARM_COMPUTE_PAR_DEFAULT 0
#define NVK_WARM_GATE_MS_DEFAULT 60000
// 取贴图视图备忘（nvk_view_memo，rp_res.c）的缺省值：鸿蒙开（#190：Pura X 静止同包只切此项各 3 局 25.1 → 26.9 帧），其余平台没有同口径读数，缺省关。
#if defined(__OHOS__)
#define NVK_VIEW_MEMO_DEFAULT 1
#else
#define NVK_VIEW_MEMO_DEFAULT 0
#endif

// 管线里 UBO 超过设备动态上限时挑几个做动态（nvk_dyn_ubo_part，backend_vulkan.c）的缺省值：鸿蒙开，其余平台没有读数，缺省关。
#if defined(__OHOS__)
#define NVK_DYN_UBO_PART_DEFAULT 1
#else
#define NVK_DYN_UBO_PART_DEFAULT 0
#endif

// 一笔绘制「和上一笔一样」的段短路（nvk_draw_same，rp_draw_same.inc）的缺省值：鸿蒙开、其余关。
//   12-03：鸿蒙按 1 档编回放核整套（-D__OHOS__）有 14 项红，#293 已修（回放核心四档 0 红）。
//   真机帧回放 f2c-archA-same1 / same2（f6600 走动重场景 2886 笔）：比对档没有新增红、开与比对出图逐遍相同；主回放循环开 28.05 / 28.04 对关 28.10 / 28.53 ms（约 1%）。
#if defined(__OHOS__)
#define NVK_DRAW_SAME_DEFAULT 1
#else
#define NVK_DRAW_SAME_DEFAULT 0
#endif

// 首用跳过时正在计遮挡的笔不跳（nvk_fu_occl，rp_draw.c rp_fu_skip_why；同苹果端 fd29da0ed2）的缺省值：鸿蒙开，安卓缺省关（没有读数）。
#if defined(__OHOS__)
#define NVK_FU_OCCL_DEFAULT 1
#else
#define NVK_FU_OCCL_DEFAULT 0
#endif

// GPU 写进「CPU 可见」贴图的内容按需落回游戏内存（nvk_tex_gpu_land，rp_res.c gland_*：GPU 写只记一项，有重叠的上传时才暂存、落回）的缺省值：鸿蒙开；安卓保持 S2Arm 原值开（6ef8a8b59 各平台缺省开）。
#if defined(__OHOS__)
#define NVK_TEX_GPU_LAND_DEFAULT 1
#else
#define NVK_TEX_GPU_LAND_DEFAULT 1
#endif

// 薄通道 b：纯清除通道改通道外清（nvk_thin_clear，rp_pass.c thin_clear_outside）的缺省值：鸿蒙 / 安卓开；debug.s2a.nvk_thin_clear=0 可回退。
#if defined(__OHOS__) || defined(__ANDROID__)
#define NVK_THIN_CLEAR_DEFAULT 1
#else
#define NVK_THIN_CLEAR_DEFAULT 0
#endif
// 通道外按绘制笔数交段：Android 缺省 64 笔，OHOS 缺省仍为 300 笔（要不要跟进由鸿蒙侧按真机读数定）。
// 最后 16 个中间值留给落回和遮挡复位是正确性保护，各平台都生效（rp_exec.c sub_split），只有笔数按平台不同。
// 宿主回放用例 t_nvn_replay 编 Android 笔数以覆盖提交边界；t_nvn_replay_split300 不带该宏，核非安卓缺省 300。
#if defined(__ANDROID__) || defined(S2A_TEST_ANDROID_SPLIT)
#define NVK_SPLIT_DRAWS_DEFAULT 64
#else
#define NVK_SPLIT_DRAWS_DEFAULT 300
#endif
#define NVK_SPLIT_IDLE_DEFAULT 0

// 显卡空闲时通道中间交段（rp_exec.c sub_split_pass，nvk_split_idle_pass 笔数）：鸿蒙 64（S2Harmony 原值）；安卓缺省关，待安卓真机证据再开
#if defined(__OHOS__)
#define NVK_SPLIT_IDLE_PASS_DEFAULT 64
#else
#define NVK_SPLIT_IDLE_PASS_DEFAULT 0
#endif

enum { NVN_PLAT_DIR_CACHE = 0, NVN_PLAT_DIR_DIAG = 1 };
// 可写目录（管线缓存 / 诊断输出）。返回的指针进程内一直有效；没有这类目录返回 NULL，调用方不落盘。线程：任意。
const char *nvn_plat_dir(int which);

// 回放循环的安全点：回放核心每执行一条命令前调一次（线程：回放所在线程，不持回放核心以外的锁）。
// 一次提交的回放可以连续跑几秒（现场编着色器、建管线），平台若有「要所有游戏线程停下」的事务（安卓运行时改内存映射），
// 在这里让本线程停到事务结束；没有这类事务的平台实现成空函数。没有事务时必须便宜（一次原子读的量级）。
void nvn_plat_safepoint(void);
// 同上，另带「停驻前收尾」：真要停驻时平台先调 quiesce（回放把交给录制线程、还在读游戏内存的拷贝收回），再停驻。
//   没有事务时不调 quiesce。可选：回放核心按弱符号调，平台没实现时退回 nvn_plat_safepoint。
void nvn_plat_safepoint_quiesce(void (*quiesce)(void));
#ifndef __cplusplus
// 可选的进程常驻 epoch。0 表示当前不需进安全点；非零仍走带收尾的安全点。NULL 时逐条进安全点。
const _Atomic unsigned *nvn_plat_safepoint_epoch_ptr(void);
#endif
// 宿主阻塞段：回放线程接下来一段只在驱动 / 宿主里（同步建管线、等后台建管线），不读写游戏内存。平台若有上面那种事务，
//   这一段按已停下计、不等它回来（驱动编一条管线可以超过事务的等待预算）；end 时若事务还没结束，停到结束再返回。
//   begin 之前调用方先把交给别的线程、还在读游戏内存的活收尾（同 quiesce）；两者之间不持回放核心以外的锁。
//   可选：回放核心按弱符号调，平台没实现时不做任何事。可嵌套（只有最外层生效）。
void nvn_plat_host_block_begin(void);
void nvn_plat_host_block_end(void);

#ifdef __cplusplus
}
#endif
