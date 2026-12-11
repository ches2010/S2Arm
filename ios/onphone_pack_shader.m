// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// App 内 Metal 着色器出库与管线归档（P2-a）：D 路库字节 + C 路 Metal 4 管线归档 + D 失效兜底。
// Mac 预检：clang -DS2A_OPS_STANDALONE -fobjc-arc ios/onphone_pack_shader.m \
//   -framework Metal -framework Foundation -lcompression -o /tmp/ops_check
#include <TargetConditionals.h>
#if !TARGET_OS_TV
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <compression.h>
#include <CommonCrypto/CommonDigest.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdatomic.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <os/lock.h>
#include <pthread.h>
#include <mach/mach.h>
#if TARGET_OS_IPHONE
#include <os/proc.h>
#endif
#include <os/log.h>
#include "onphone_pack_shader.h"

// ---- 日志 ----
static os_log_t g_log_obj(void) {
    static os_log_t l; static dispatch_once_t t;
    dispatch_once(&t, ^{ l = os_log_create("com.s2arm.onphonePack", "shader"); });
    return l;
}
#define SLOG(fmt, ...) os_log(g_log_obj(), fmt, ##__VA_ARGS__)
#define SLOG_ERR(fmt, ...) os_log_error(g_log_obj(), fmt, ##__VA_ARGS__)

// 具名兜底日志子系统（onphonePack.shader.dFallback）
static os_log_t g_fallback_log(void) {
    static os_log_t l; static dispatch_once_t t;
    dispatch_once(&t, ^{ l = os_log_create("com.s2arm.onphonePack", "dFallback"); });
    return l;
}
#define FLOG(fmt, ...) os_log_error(g_fallback_log(), fmt, ##__VA_ARGS__)

// ---- 私有方法前向声明 ----
@interface MTLLibrary_S2A : NSObject
- (BOOL)serializeToURL:(NSURL *)url error:(NSError **)error;
@end

// ---- 设备（单例，出包期间常驻）----
static id<MTLDevice> get_device(void) {
    static id<MTLDevice> dev; static dispatch_once_t t;
    dispatch_once(&t, ^{ dev = MTLCreateSystemDefaultDevice(); });
    return dev;
}

// 编译约定（12-10）：同 Mac 出包的 iOS 链（dsh Build.cs IosMetal：-mios-version-min=18.0 即 Metal 3.2、-fmetal-math-mode=relaxed、-fpreserve-invariance），
//   出包编库、试编、后台编基础管线的顶点 / 片元库都用它（归档按函数查，库与管线两边编法要一样）。原先 [MTLCompileOptions new]：语言版本取系统最新
//   （iOS 27 = Metal 4.1）、快速数学（编译器可认定没有 NaN / Inf，删掉翻译出的 isnan 选择）、不保 [[invariant]]——与 Mac 出的库语义不同；
//   且 4.1 的标准库纹理模板实例化慢约一倍：手机出包的真实批源码 12 批，Mac 上编 10.9 → 5.6 秒（段 7 编库几乎全是编译服务算力，路数已满）
static MTLCompileOptions *pack_msl_opts(void) {
    MTLCompileOptions *o = [MTLCompileOptions new];
    o.preserveInvariance = YES;
    if (@available(macOS 15.0, iOS 18.0, *)) { o.languageVersion = MTLLanguageVersion3_2; o.mathMode = MTLMathModeRelaxed; }
    else {   // 18 以前：系统最新就是 3.1，不另设
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
        o.fastMathEnabled = NO;   // 18 以前没有 mathMode：关快速数学是最接近 relaxed 的一档（保 NaN / Inf）
#pragma clang diagnostic pop
    }
    return o;
}

// ---- 读回抽验计数器 ----
static _Atomic(size_t) g_rb_idx;    // 当前批已编库序号（0 起）
static _Atomic(size_t) g_rb_total;  // 本批总键数（由外部 s2a_onphone_shader_batch_begin 设）

void s2a_onphone_shader_batch_begin(size_t total) {
    atomic_store(&g_rb_idx, 0);
    atomic_store(&g_rb_total, total);
}

// ---- D 路能力探测 ----
int s2a_dsh_check(const char *probe_out) {
    id<MTLDevice> dev = get_device();
    if (!dev) { SLOG_ERR("s2a_dsh_check: 无 Metal 设备"); return 0; }
    // 用空源码编一个最小库，只为拿到实例检查方法
    MTLCompileOptions *o = pack_msl_opts();
    NSError *e = nil;
    id<MTLLibrary> lib = [dev newLibraryWithSource:
        @"#include <metal_stdlib>\nusing namespace metal;\nkernel void _s2a_probe(uint i [[thread_position_in_grid]]) {}"
                                           options:o error:&e];
    if (!lib) {
        SLOG_ERR("s2a_dsh_check: 探针源码编译失败 %{public}@", e.localizedDescription);
        return 0;
    }
    BOOL has = [lib respondsToSelector:@selector(serializeToURL:error:)];
    SLOG("s2a_dsh_check: 库类 %{public}s，serializeToURL:error: = %d",
         object_getClassName(lib), (int)has);
    if (!has) {
        FLOG("触发点=check 键数=0 首个报错=serializeToURL:error: 不响应");
        return 0;
    }
    if (probe_out) {
        NSURL *u = [NSURL fileURLWithPath:@(probe_out)];
        NSError *we = nil;
        BOOL ok = ((BOOL (*)(id, SEL, NSURL *, NSError **))objc_msgSend)(
            lib, @selector(serializeToURL:error:), u, &we);
        if (!ok) {
            SLOG_ERR("s2a_dsh_check: 探针落盘失败 %{public}@", we.localizedDescription);
            FLOG("触发点=check_write 键数=0 首个报错=%{public}@", we.localizedDescription);
            return 0;
        }
    }
    return 1;
}

// ---- 编译回调 ----
static s2a_metal_compile_cb g_metal_cb;
void s2a_dsh_set_metal_cb(s2a_metal_compile_cb cb) { g_metal_cb = cb; }

// 判断是否需要抽验本键（首个 + 每百个 + 末个）
static int should_verify(size_t idx, size_t total) {
    return idx == 0 || (total > 1 && idx == total - 1) || (idx % 100 == 0);
}

// newLibraryWithData 读回（与 graphics/nvn/lib_pack.inc 运行时读法相同）
static BOOL verify_lib_bytes(const char *path, NSError **out_err) {
    NSData *d = [NSData dataWithContentsOfFile:@(path) options:0 error:out_err];
    if (!d) return NO;
    dispatch_data_t dd = dispatch_data_create(d.bytes, d.length,
        dispatch_get_global_queue(QOS_CLASS_UTILITY, 0),
        ^{ (void)d; /* retain */ });
    id<MTLDevice> dev = get_device();
    id<MTLLibrary> lib = [dev newLibraryWithData:dd error:out_err];
    return lib != nil;
}

// ---- 源码存件目录（管线段：Metal 4 建管线要源码）----
// 这里只记目录、经 s2a_onphone_shader_capture_dir 交给 dsh（pack/onphone/nx_unpack_lib/DshApi.cs 每次出库开头取）；
//   存件由 dsh 的 Metal.Compile / Metal.Cached 按库字节内容寻址写（<目录>/<sha256(库字节)>.metal，见本头文件注释），编译回调本身不存：
//   批库（片元按批编，库名是批名）与缓存命中（不进回调）都要有源码，只有 dsh 那一层每份库都过手。
static char g_cap_dir[1024];

void s2a_onphone_shader_capture_msl(const char *dir) {
    if (!dir) { g_cap_dir[0] = 0; return; }
    snprintf(g_cap_dir, sizeof g_cap_dir, "%s", dir);
}

const char *s2a_onphone_shader_capture_dir(void) {
    return g_cap_dir[0] ? g_cap_dir : NULL;
}

void s2a_onphone_shader_dfallback(const char *trigger, size_t keys, const char *first_err) {
    FLOG("触发点=%{public}s 键数=%zu 首个报错=%{public}s",
         trigger ? trigger : "?", keys, first_err ? first_err : "");
}

int s2a_metal_compile_impl(const char *msl, size_t msl_len,
                            const char *out_path, size_t out_cap,
                            char *err, size_t err_cap) {
    (void)out_cap;
    id<MTLDevice> dev = get_device();
    if (!dev) {
        snprintf(err, err_cap, "无 Metal 设备");
        return 2;
    }
    NSString *src = [[NSString alloc] initWithBytes:msl length:msl_len
                                           encoding:NSUTF8StringEncoding];
    MTLCompileOptions *o = pack_msl_opts();
    NSError *e = nil;
    id<MTLLibrary> lib = [dev newLibraryWithSource:src options:o error:&e];
    if (!lib) {
        NSString *msg = e.localizedDescription ?: @"编译失败";
        snprintf(err, err_cap, "%s", msg.UTF8String);
        return 1;
    }
    // D 路序列化能力检查
    if (![lib respondsToSelector:@selector(serializeToURL:error:)]) {
        snprintf(err, err_cap, "serializeToURL:error: 不响应");
        FLOG("触发点=compile 键数=0 首个报错=serializeToURL:error: 不响应");
        return 2;
    }
    NSURL *u = [NSURL fileURLWithPath:@(out_path)];
    e = nil;
    BOOL ok = ((BOOL (*)(id, SEL, NSURL *, NSError **))objc_msgSend)(
        lib, @selector(serializeToURL:error:), u, &e);
    if (!ok) {
        NSString *msg = e.localizedDescription ?: @"serializeToURL 返回 NO";
        snprintf(err, err_cap, "%s", msg.UTF8String);
        FLOG("触发点=serialize 键数=0 首个报错=%{public}@", msg);
        return 2;
    }
    // 读回抽验
    size_t idx = atomic_fetch_add(&g_rb_idx, 1);
    size_t total = atomic_load(&g_rb_total);
    if (should_verify(idx, total)) {
        NSError *ve = nil;
        if (!verify_lib_bytes(out_path, &ve)) {
            NSString *msg = ve.localizedDescription ?: @"newLibraryWithData 读回失败";
            snprintf(err, err_cap, "%s", msg.UTF8String);
            FLOG("触发点=readback idx=%zu 总键数=%zu 首个报错=%{public}@",
                 idx, total, msg);
            return 2;
        }
    }
    return 0;
}

// 暴露给宿主进程内调用的入口（NativeAOT dsh 经函数指针转发到这里）
s2a_metal_compile_cb s2a_onphone_shader_compile_cb_get(void) {
    return s2a_metal_compile_impl;
}

// ---- 基础管线归档（C 路）----
static NSString *hybrid_pkg_name(NSString *vs, NSString *fs, NSString *entry) {
    char buf[256];
    snprintf(buf, sizeof buf, "%s_b\t%s_b\t%s", vs.UTF8String, fs.UTF8String, entry.UTF8String);
    unsigned char dg[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256(buf, (CC_LONG)strlen(buf), dg);
    char hex[41];   // 设备 hybrid_pkg_name 取前 20 字节十六进制（base_pipelines.py bkey 同式）；给全 64 位设备就查不中
    for (int i = 0; i < 20; i++)
        snprintf(hex + 2 * i, 3, "%02x", dg[i]);
    return [@"p" stringByAppendingString:@(hex)];
}

// lzfse 压缩（libcompression，与 Mac 同库同流）：LZFSE 不扩张（流头 + 块头最多几百字节），
//   上限 = 原长 + 4096 足够，避免用 NULL 目的址探容量（编译器判非空参数）
static NSData *lzfse_compress(NSData *src) {
    size_t cap = src.length + 4096;
    NSMutableData *out = [NSMutableData dataWithLength:cap];
    size_t n = compression_encode_buffer(out.mutableBytes, out.length,
        src.bytes, src.length, NULL, COMPRESSION_LZFSE);
    if (n == 0 || n > cap) return nil;
    out.length = n;
    return out;
}

// 一路编基础管线的状态（12-09：装完后台编按路数并行，每路一个）：
//   编译器 + CaptureBinaries 序列化器每路建一次、逐对复用——serializeAsArchiveAndFlushToURL 落盘后清空已收的管线（Mac 实测：同一编译器 flush 后再建的那份
//   与新编译器单独建的同大小，不 flush 连建两条是两倍），原先每对新建一个编译器；建管线成了但落盘没成时这一路的编译器作废重建，免得下一对的归档带上它。
//   片元库单槽缓存（片元源码相同的对连着编，一段批库源码只编一次）
// 字段 cc / ser 是 MTL4Compiler / MTL4PipelineDataSetSerializer（26 起才有）：不写类型，免得整个类要标可用版本
@interface S2ABpLane : NSObject { @public id cc, ser; id<MTLLibrary> fsLib; unsigned char fsSha[CC_SHA256_DIGEST_LENGTH]; }
@end
@implementation S2ABpLane
@end
static S2ABpLane *g_lane0;   // 出包里逐对调（s2a_onphone_build_base_pipeline，调用串行）与预热对用的那一路

// 顶点库缓存（12-09）：原先每对都从源码现编顶点库，同一支顶点配多少个片元就编多少遍；按源码 sha256 缓存（库可跨 MTL4Compiler 复用、归档只收管线二进制）。
//   12-10 起按最近使用淘汰（LRU），总量按源码字节计、上限 S2A_BG_VS_CACHE_BYTES（缺省 256 MB；一段批库源码约 0.5 MB，载入后常驻约 0.54 MB，Mac 实测 32 段）。
//   原先满 256 份整个清空：清单按片元段排、段内顶点段来回切，顶点段多于 256 时反复重编（按材质配对的 1.8 万对模拟要编 5050 次，放得下全部 352 段时 352 次）。
//   片元库不用 LRU：清单片元段在外层（shader_build.py 排序），一段在一路里是连着的，单槽就是每段编一次；反过来顶点在外层，片元有两三千段、放不下，要重编上万次。
//   各路共用，锁只护字典，编译在锁外（两路同时缺同一份各编各的，后到的覆盖，结果相同）
// 逐对分步计时（12-10：拆「每对 0.5 秒」花在哪）：顶点库编 / 片元库编 / 建管线 / 归档（落盘 + lzfse + 写）各自累计微秒与次数，各路共用、原子累加；
//   bg_run 开头清零，bg_stats.json 的 step 记下（微秒）。只计成功走完的那一步
enum { ST_VS, ST_FS, ST_PSO, ST_AR, ST_N };
static _Atomic uint64_t g_st_us[ST_N], g_st_n[ST_N];
static inline uint64_t st_now(void) { return (uint64_t)(CFAbsoluteTimeGetCurrent() * 1e6); }
static inline void st_add(int k, uint64_t t0) { atomic_fetch_add(&g_st_us[k], st_now() - t0); atomic_fetch_add(&g_st_n[k], 1); }
static NSMutableDictionary<NSData *, id<MTLLibrary>> *g_vs_libs;
static NSMutableArray<NSData *> *g_vs_order;   // 最近使用在尾
static NSMutableDictionary<NSData *, NSNumber *> *g_vs_bytes; static uint64_t g_vs_total;
static os_unfair_lock g_vs_mu = OS_UNFAIR_LOCK_INIT;
static uint64_t vs_cache_cap(void) { const char *e = getenv("S2A_BG_VS_CACHE_BYTES"); long long v = e ? atoll(e) : 0; return v > 0 ? (uint64_t)v : 256ull << 20; }
static void vs_init(void) { if (!g_vs_libs) { g_vs_libs = [NSMutableDictionary dictionary]; g_vs_order = [NSMutableArray array]; g_vs_bytes = [NSMutableDictionary dictionary]; g_vs_total = 0; } }   // 调用方持 g_vs_mu
static void vs_touch(NSData *k) { [g_vs_order removeObject:k]; [g_vs_order addObject:k]; }   // 调用方持 g_vs_mu

void s2a_onphone_build_base_pipeline_end(void) { g_lane0 = nil; os_unfair_lock_lock(&g_vs_mu); g_vs_libs = nil; g_vs_order = nil; g_vs_bytes = nil; g_vs_total = 0; os_unfair_lock_unlock(&g_vs_mu); }

// 拉取式顶点 MSL 加上固定 top-level 拉取头（生成 _bp 壳的替身：这里直接以编译入口的
// 名字重建函数，不依赖拉取库容器——MSL 里 main0/main0_d 已是翻译器出的拉取入口）
static int build_pipeline_pair(S2ABpLane *L,
    const char *vs_key, const char *fs_key,
    const char *vs_msl, size_t vs_msl_len,
    const char *fs_msl, size_t fs_msl_len,
    const char *pull_entry, const char *fs_entry,
    const char *out_dir,
    char *out_name_buf, size_t out_name_cap,
    char *err, size_t err_cap) {
    if (@available(macOS 26.0, iOS 26.0, *)) {
        id<MTLDevice> dev = get_device();
        if (!dev) { snprintf(err, err_cap, "无 Metal 设备"); return 1; }
        // 这一路的 MTL4Compiler（挂 CaptureBinaries 序列化器）：第一次用或上一对作废后建
        NSError *e = nil;
        if (!L->cc) {
            MTL4PipelineDataSetSerializerDescriptor *sdsc = [MTL4PipelineDataSetSerializerDescriptor new];
            sdsc.configuration = MTL4PipelineDataSetSerializerConfigurationCaptureBinaries;
            L->ser = [dev newPipelineDataSetSerializerWithDescriptor:sdsc];
            MTL4CompilerDescriptor *cdsc = [MTL4CompilerDescriptor new];
            cdsc.pipelineDataSetSerializer = L->ser;
            L->cc = [dev newCompilerWithDescriptor:cdsc error:&e];
            if (!L->cc) {
                snprintf(err, err_cap, "建 MTL4Compiler 失败：%s", e.localizedDescription.UTF8String ?: "?");
                return 1;
            }
        }
        id<MTL4Compiler> cc = L->cc; id<MTL4PipelineDataSetSerializer> ser = L->ser;
        unsigned char vsha[CC_SHA256_DIGEST_LENGTH];
        CC_SHA256(vs_msl, (CC_LONG)vs_msl_len, vsha);
        NSData *vk = [NSData dataWithBytes:vsha length:sizeof vsha];
        os_unfair_lock_lock(&g_vs_mu);
        vs_init();
        id<MTLLibrary> vlib = g_vs_libs[vk];
        if (vlib) vs_touch(vk);
        os_unfair_lock_unlock(&g_vs_mu);
        if (!vlib) {
            MTL4LibraryDescriptor *vld = [MTL4LibraryDescriptor new];
            vld.source = [[NSString alloc] initWithBytes:vs_msl length:vs_msl_len encoding:NSUTF8StringEncoding];
            vld.options = pack_msl_opts();
            vld.name = @(vs_key);
            e = nil;
            uint64_t tv = st_now();
            vlib = [cc newLibraryWithDescriptor:vld error:&e];
            if (!vlib) {
                snprintf(err, err_cap, "顶点库编失败（%s）：%s", vs_key,
                         e.localizedDescription.UTF8String ?: "?");
                return 1;
            }
            st_add(ST_VS, tv);
            os_unfair_lock_lock(&g_vs_mu);
            vs_init();
            if (!g_vs_libs[vk]) {
                uint64_t cap = vs_cache_cap();
                while (g_vs_order.count && g_vs_total + vs_msl_len > cap) {   // 先淘汰最久没用的，腾出这一份的字节
                    NSData *old = g_vs_order.firstObject; [g_vs_order removeObjectAtIndex:0];
                    g_vs_total -= g_vs_bytes[old].unsignedLongLongValue; [g_vs_bytes removeObjectForKey:old]; [g_vs_libs removeObjectForKey:old];
                }
                g_vs_bytes[vk] = @(vs_msl_len); g_vs_total += vs_msl_len;
            }
            g_vs_libs[vk] = vlib; vs_touch(vk);
            os_unfair_lock_unlock(&g_vs_mu);
        }
        // 片元库按源码 sha256 单槽缓存：一段批库源码被批里上百个键共用、整段几百 KB，逐对重编是同一份活；
        //   调用方（shader_build.py）按片元源码排好序，换源码时先放掉旧库再编新的，同一时刻只留一份
        unsigned char fsha[CC_SHA256_DIGEST_LENGTH];
        CC_SHA256(fs_msl, (CC_LONG)fs_msl_len, fsha);
        id<MTLLibrary> flib = nil;
        if (L->fsLib && !memcmp(fsha, L->fsSha, sizeof fsha)) flib = L->fsLib;
        else {
            L->fsLib = nil;
            MTL4LibraryDescriptor *fld = [MTL4LibraryDescriptor new];
            fld.source = [[NSString alloc] initWithBytes:fs_msl length:fs_msl_len encoding:NSUTF8StringEncoding];
            fld.options = pack_msl_opts();
            fld.name = @(fs_key);
            e = nil;
            uint64_t tf = st_now();
            flib = [cc newLibraryWithDescriptor:fld error:&e];
            if (!flib) {
                snprintf(err, err_cap, "片元库编失败（%s）：%s", fs_key,
                         e.localizedDescription.UTF8String ?: "?");
                return 1;
            }
            st_add(ST_FS, tf);
            L->fsLib = flib;
            memcpy(L->fsSha, fsha, sizeof fsha);
        }
        // 函数描述符（照探针 fdesc4）
        // 拉取入口的真名：批库（12-09 起 _bp 按批合编）里是 s<顶点键前 16 位>_<入口>，逐键编 / 旧包就是入口本名（同设备 nvn_hybrid.inc pull_fn）；
        //   归档文件名照旧按入口本名（hybrid_pkg_name），设备查的就是它
        NSString *vname = @(pull_entry), *vpre = [NSString stringWithFormat:@"s%.16s_%s", vs_key, pull_entry];
        if ([vlib.functionNames containsObject:vpre]) vname = vpre;
        MTL4LibraryFunctionDescriptor *vfd = [MTL4LibraryFunctionDescriptor new];
        vfd.name = vname; vfd.library = vlib;
        id<MTLFunction> vfn = [vlib newFunctionWithName:vname];
        id vd4 = vfd;
        if (vfn && vfn.functionConstantsDictionary.count) {
            MTL4SpecializedFunctionDescriptor *sd = [MTL4SpecializedFunctionDescriptor new];
            sd.functionDescriptor = vfd;
            MTLFunctionConstantValues *vcv = [MTLFunctionConstantValues new];
            static const uint8_t vzero[64] = {0};
            for (MTLFunctionConstant *c in vfn.functionConstantsDictionary.allValues)
                if (c.required) [vcv setConstantValue:vzero type:c.type atIndex:c.index];
            sd.constantValues = vcv;
            vd4 = sd;
        }
        MTL4LibraryFunctionDescriptor *ffd = [MTL4LibraryFunctionDescriptor new];
        ffd.name = @(fs_entry); ffd.library = flib;
        id<MTLFunction> ffn = [flib newFunctionWithName:@(fs_entry)];
        id fd4 = ffd;
        if (ffn && ffn.functionConstantsDictionary.count) {
            MTL4SpecializedFunctionDescriptor *sd = [MTL4SpecializedFunctionDescriptor new];
            sd.functionDescriptor = ffd;
            MTLFunctionConstantValues *fcv = [MTLFunctionConstantValues new];
            static const uint8_t fzero[64] = {0};
            for (MTLFunctionConstant *c in ffn.functionConstantsDictionary.allValues)
                if (c.required) [fcv setConstantValue:fzero type:c.type atIndex:c.index];
            sd.constantValues = fcv;
            fd4 = sd;
        }
        // 管线描述符（照 base_pipelines.py / t_base_pipelines.m：8 附件 Unspec、无顶点描述、采样 1、alpha 关、拓扑未指定）
        MTL4RenderPipelineDescriptor *d = [MTL4RenderPipelineDescriptor new];
        d.vertexFunctionDescriptor = vd4;
        d.fragmentFunctionDescriptor = fd4;
        d.rasterSampleCount = 1;
        d.inputPrimitiveTopology = MTLPrimitiveTopologyClassUnspecified;
        d.alphaToCoverageState = MTL4AlphaToCoverageStateDisabled; d.alphaToOneState = MTL4AlphaToOneStateDisabled;
        for (int i = 0; i < 8; i++) { MTL4RenderPipelineColorAttachmentDescriptor *ca = d.colorAttachments[i];
            ca.pixelFormat = MTLPixelFormatUnspecialized; ca.writeMask = MTLColorWriteMaskUnspecialized; ca.blendingState = MTL4BlendStateUnspecialized;
            ca.sourceRGBBlendFactor = ca.destinationRGBBlendFactor = ca.sourceAlphaBlendFactor = ca.destinationAlphaBlendFactor = MTLBlendFactorUnspecialized;
            ca.rgbBlendOperation = ca.alphaBlendOperation = MTLBlendOperationUnspecialized; }
        e = nil;
        uint64_t tp = st_now();
        id obj = [cc newRenderPipelineStateWithDescriptor:d compilerTaskOptions:nil error:&e];
        if (!obj) {
            snprintf(err, err_cap, "MTL4 建管线失败（%s+%s）：%s", vs_key, fs_key,
                     e.localizedDescription.UTF8String ?: "?");
            L->cc = nil; L->ser = nil;   // 序列化器里可能留了半截：这一路换新的
            return 1;
        }
        st_add(ST_PSO, tp); uint64_t ta = st_now();
        // 归档落盘
        NSString *base = hybrid_pkg_name(@(vs_key), @(fs_key), @(pull_entry));
        NSString *raw = [@(out_dir) stringByAppendingPathComponent:
            [base stringByAppendingString:@".mtl4archive"]];
        e = nil;
        BOOL ok = [ser serializeAsArchiveAndFlushToURL:[NSURL fileURLWithPath:raw] error:&e];
        if (!ok) {
            snprintf(err, err_cap, "归档落盘失败：%s", e.localizedDescription.UTF8String ?: "?");
            L->cc = nil; L->ser = nil;   // 没 flush 掉这一条：换新的，免得下一对的归档带上它
            return 1;
        }
        // lzfse 压缩
        NSData *rawd = [NSData dataWithContentsOfFile:raw options:0 error:nil];
        if (!rawd) { snprintf(err, err_cap, "读回归档字节失败"); return 1; }
        NSData *comp = lzfse_compress(rawd);
        if (!comp) { snprintf(err, err_cap, "lzfse 压缩失败"); return 1; }
        NSString *cf = [raw stringByAppendingString:@".lzfse"];
        if (![comp writeToFile:cf atomically:YES]) {
            snprintf(err, err_cap, "写压缩归档失败");
            return 1;
        }
        [[NSFileManager defaultManager] removeItemAtPath:raw error:nil];
        st_add(ST_AR, ta);
        if (out_name_buf)
            snprintf(out_name_buf, out_name_cap, "%s",
                [[base stringByAppendingString:@".mtl4archive.lzfse"] UTF8String]);
        SLOG("base_pipeline %s+%s entry=%s ok size=%lu",
             vs_key, fs_key, pull_entry, (unsigned long)comp.length);
        return 0;
    }
    snprintf(err, err_cap, "系统低于 26，无 Metal 4");
    return 1;
}

int s2a_onphone_build_base_pipeline(
    const char *vs_key, const char *fs_key,
    const char *vs_msl, size_t vs_msl_len,
    const char *fs_msl, size_t fs_msl_len,
    const char *pull_entry, const char *fs_entry,
    const char *out_dir,
    char *out_name_buf, size_t out_name_cap,
    char *err, size_t err_cap) {
    char ebuf[1024];
    int rc;
    @autoreleasepool {   // ctypes 从 Python 线程调，那里没有自动释放池：每对的临时对象（归档读回字节等）当场放掉，上万对不累积
        if (!g_lane0) g_lane0 = [S2ABpLane new];
        rc = build_pipeline_pair(g_lane0, vs_key, fs_key, vs_msl, vs_msl_len, fs_msl, fs_msl_len,
                                 pull_entry, (fs_entry && *fs_entry) ? fs_entry : "main0",
                                 out_dir, out_name_buf, out_name_cap,
                                 ebuf, sizeof ebuf);
    }
    if (rc && err) snprintf(err, err_cap, "%s", ebuf);
    return rc;
}

static const char WARM_SRC_V[] =
    "#include <metal_stdlib>\nusing namespace metal;\n"
    "vertex float4 s2a_warm_v(uint v [[vertex_id]]) { return float4(0, 0, 0, 1); }\n";
static const char WARM_SRC_F[] =
    "#include <metal_stdlib>\nusing namespace metal;\n"
    "fragment float4 s2a_warm_f() { return float4(0); }\n";

int s2a_onphone_build_warm_pair(const char *out_dir, char *err, size_t err_cap) {
    // 库字节（D 路）
    char path[1024];
    snprintf(path, sizeof path, "%s/s2a_warm.metallib", out_dir);
    atomic_store(&g_rb_idx, 0); atomic_store(&g_rb_total, 1);
    char ebuf[1024]; int rc;
    rc = s2a_metal_compile_impl(WARM_SRC_V, strlen(WARM_SRC_V), path, 0,
                                ebuf, sizeof ebuf);
    if (rc != 0) {
        // 顶点库编不成再试整段（两函数放一个库：预热对同库）
        snprintf(path, sizeof path, "%s/s2a_warm.metallib", out_dir);
        rc = s2a_metal_compile_impl(
            "#include <metal_stdlib>\nusing namespace metal;\n"
            "vertex float4 s2a_warm_v(uint v [[vertex_id]]) { return float4(0, 0, 0, 1); }\n"
            "fragment float4 s2a_warm_f() { return float4(0); }\n",
            strlen(
            "#include <metal_stdlib>\nusing namespace metal;\n"
            "vertex float4 s2a_warm_v(uint v [[vertex_id]]) { return float4(0, 0, 0, 1); }\n"
            "fragment float4 s2a_warm_f() { return float4(0); }\n"),
            path, 0, ebuf, sizeof ebuf);
    }
    if (rc != 0) {
        if (err) snprintf(err, err_cap, "预热库：%s", ebuf);
        return rc;
    }
    // 管线归档（C 路）：文件名 s2a_warm.mtl4archive.lzfse
    char name[256];
    char obuf[1024];
    int prc = build_pipeline_pair([S2ABpLane new],
        "s2a_warm_v", "s2a_warm_f",
        WARM_SRC_V, sizeof(WARM_SRC_V) - 1,
        WARM_SRC_F, sizeof(WARM_SRC_F) - 1,
        "s2a_warm_v", "s2a_warm_f",
        out_dir, name, sizeof name, obuf, sizeof obuf);
    if (prc == 0) {
        // 改名为 s2a_warm.mtl4archive.lzfse（设备 hybrid_pkg_warm 按这个名字找）
        NSString *from = [@(out_dir) stringByAppendingPathComponent:@(name)];
        NSString *to = [@(out_dir) stringByAppendingPathComponent:@"s2a_warm.mtl4archive.lzfse"];
        [[NSFileManager defaultManager] removeItemAtPath:to error:nil];
        if (![[NSFileManager defaultManager] moveItemAtPath:from toPath:to error:nil]) {
            if (err) snprintf(err, err_cap, "预热归档改名失败");
            return 1;
        }
    } else if (err) snprintf(err, err_cap, "预热归档：%s", obuf);
    return prc;
}

// ---- 装完后台编基础管线（12-09：「首装只等开局一段 + 后台编 + 基础版本顶上」的管线这一层）----
// 段 7 只出库与预热对，逐对基础管线不在出包里编（一款大型 3D 游戏 4021 对约 455 秒）：shader_build.py 把清单与要用的 MSL 源码写进
//   <pipelines.ios版本>/.bg/（plan.tsv + src/<sha256>.metal），随资源包装进游戏库；装完后 App 起这个函数在后台逐对编。
//   设备运行时（nvn_hybrid.inc hybrid_pkg_base）每次查都按文件名读 <对名>.mtl4archive.lzfse，这里补出一个就当场查得中；
//   没编到的对照旧由起局预热（hybrid_prebuild）或首遇后台现建基础版本顶上。
// 续跑：已有输出文件的对跳过，所以 App 被杀 / 玩着游戏退出都不丢进度，下次 App 起来（游戏库出现）再调就接着编；整张清单走完一遍才删 .bg/。
// 顺序：本款管线种子（wire/<程序号>/pso_user.tsv、pso_cloud.tsv 与随包 pso_manifest.tsv 的 R 行）里出现的对排前面（开局前缀），
//   其余按清单原序（片元源码相同的连着，单槽缓存只编一次）。
// 同一进程同一时刻只跑一份（单槽片元库缓存不可并发）：已有一份在跑返回 3。
// 让路（12-09）：出包在跑时不编——两者抢同一台机器，且装库会把正在编的这款资源包换进 trash（源码没了，余下的对全记成缺源码、白编一轮）；
//   每对编之前问 yield，要让就停、返回 4，.bg/ 原样留着，出包结束后由 onphone_pack.m 再起。
// 认包按目录本身、不按路径：开跑时打开 pdir 记下身份（设备号 + inode），每对编之前核一次路径上还是不是它——
//   换包（手机出包装库、电脑推送、重装、更新都会把同一路径换成新的一份）就立即停、返回 5，不写 bg_stats、不删 .bg/（那已是新包的），由新包自己起一轮。
//   产物先编进本路的临时目录，再经目录句柄 renameat 放进这一份包；bg_stats 与删 .bg/ 也经句柄做——在编的那一对完成时包已换，落进的也是旧的那份。
static pthread_mutex_t g_bg_mu = PTHREAD_MUTEX_INITIALIZER;

// R 行 = pso_skey 十六进制：前 24 字节顶点键串、再 24 字节片元键串（C 字符串「<16 位键>_b」，同 base_pipelines.py seed_pairs）
static void bg_seed_pairs(NSString *f, NSMutableSet<NSString *> *out) {
    NSData *d = [NSData dataWithContentsOfFile:f options:NSDataReadingMappedIfSafe error:nil];
    if (!d.length) return;
    NSString *t = [[NSString alloc] initWithData:d encoding:NSUTF8StringEncoding];
    for (NSString *l in [t componentsSeparatedByString:@"\n"]) {
        if (l.length < 2 + 96 || ![l hasPrefix:@"R\t"]) continue;
        const char *h = l.UTF8String + 2; char k[2][25]; int bad = 0;
        for (int i = 0; i < 48 && !bad; i++) {
            unsigned v; if (sscanf(h + 2 * i, "%2x", &v) != 1) { bad = 1; break; }
            k[i / 24][i % 24] = (char)v;
        }
        if (bad) continue;
        k[0][24] = k[1][24] = 0;
        size_t n0 = strnlen(k[0], 24), n1 = strnlen(k[1], 24);
        if (n0 == 18 && !strcmp(k[0] + 16, "_b")) k[0][16] = 0, n0 = 16;
        if (n1 == 18 && !strcmp(k[1] + 16, "_b")) k[1][16] = 0, n1 = 16;
        if (n0 == 16 && n1 == 16) [out addObject:[NSString stringWithFormat:@"%s\t%s", k[0], k[1]].uppercaseString];
    }
}

static int bg_run_locked(const char *pdir, const char *seed_dir, int (*yield)(void), char *summary, size_t cap) {
    NSString *P = @(pdir), *bg = [P stringByAppendingPathComponent:@".bg"], *plan = [bg stringByAppendingPathComponent:@"plan.tsv"];
    @autoreleasepool {
        CFAbsoluteTime t0 = CFAbsoluteTimeGetCurrent();
        for (int k = 0; k < ST_N; k++) { atomic_store(&g_st_us[k], 0); atomic_store(&g_st_n[k], 0); }
        NSString *txt = [NSString stringWithContentsOfFile:plan encoding:NSUTF8StringEncoding error:nil];
        if (!txt) { if (summary) snprintf(summary, cap, "后台基础管线：清单读不出（%s）", plan.UTF8String); return 2; }
        int pfd = open(pdir, O_RDONLY | O_DIRECTORY | O_CLOEXEC); struct stat id0;
        if (pfd < 0 || fstat(pfd, &id0)) { if (pfd >= 0) close(pfd); if (summary) snprintf(summary, cap, "后台基础管线：目录打不开（%s）", pdir); return 2; }
        BOOL (^swapped_now)(void) = ^BOOL { struct stat s; return stat(pdir, &s) || s.st_dev != id0.st_dev || s.st_ino != id0.st_ino; };
        NSString *stage0 = [NSTemporaryDirectory() stringByAppendingPathComponent:[NSString stringWithFormat:@"s2a_bg_%d", getpid()]];
        [NSFileManager.defaultManager removeItemAtPath:stage0 error:nil];
        NSMutableArray<NSArray<NSString *> *> *rows = [NSMutableArray array];
        for (NSString *l in [txt componentsSeparatedByString:@"\n"]) {
            if (!l.length || [l hasPrefix:@"#"]) continue;
            NSArray<NSString *> *c = [l componentsSeparatedByString:@"\t"];   // 顶点键 片元键 拉取入口 片元入口 顶点源码 sha 片元源码 sha
            if (c.count >= 6) [rows addObject:c];
        }
        NSMutableSet<NSString *> *seed = [NSMutableSet set];
        if (seed_dir) for (NSString *n in @[@"pso_user.tsv", @"pso_cloud.tsv"]) bg_seed_pairs([@(seed_dir) stringByAppendingPathComponent:n], seed);
        bg_seed_pairs([P.stringByDeletingLastPathComponent stringByAppendingPathComponent:@"pso_manifest.tsv"], seed);
        NSMutableArray *first = [NSMutableArray array], *rest = [NSMutableArray array];
        for (NSArray<NSString *> *c in rows)
            [([seed containsObject:[NSString stringWithFormat:@"%@\t%@", c[0], c[1]].uppercaseString] ? first : rest) addObject:c];
        NSUInteger nseed = first.count; [first addObjectsFromArray:rest];
        NSString *src = [bg stringByAppendingPathComponent:@"src"];
        __block _Atomic(size_t) ok = 0, have = 0, fail = 0, nosrc = 0, done = 0; __block _Atomic(int) stop = 0, swapped = 0; char first_err[400] = "", *fe = first_err;
        // 按路数并行（12-09）：清单按片元源码切成连续的「单元」（同一段片元源码的对连着，一路里单槽片元缓存只编一次），各路按序领单元——种子对排在清单前面，所以先被领走。
        //   每路一个编译器（S2ABpLane），顶点库缓存各路共用。路数 = 核数一半、至多 4（编译在系统编译服务进程里跑；后台编可能与游戏同时，不吃满）；S2A_BG_LANES 可指定
        //   单元另设大小上限（每路约 8 个单元）：单阶段程序的款（每个顶点着色器配同一个覆盖片元，graphics 侧 SeparablePairs）整张清单只有一种片元源码，
        //   只按片元切 = 1 个单元 = 只开 1 路（12-09 真机冷态 4021 对 1 路 2031 秒）。切开的代价是每段在领它的那路多编一次同一个片元
        long lanes = (long)NSProcessInfo.processInfo.activeProcessorCount / 2; if (lanes > 4) lanes = 4;
        const char *le = getenv("S2A_BG_LANES"); if (le && atol(le) > 0) lanes = atol(le);
        if (lanes < 1) lanes = 1;
        NSUInteger umax = (first.count + (NSUInteger)lanes * 8 - 1) / ((NSUInteger)lanes * 8); if (umax < 1) umax = 1;
        NSMutableArray<NSValue *> *units = [NSMutableArray array];
        for (NSUInteger i = 0; i < first.count;) {
            NSUInteger j = i + 1; while (j < first.count && j - i < umax && [first[j][5] isEqualToString:first[i][5]]) j++;
            [units addObject:[NSValue valueWithRange:NSMakeRange(i, j - i)]]; i = j;
        }
        if ((NSUInteger)lanes > units.count) lanes = units.count ? (long)units.count : 1;
        // 进度行（只回界面不写进度文件的步骤，卡死和在走分不清）：<pdir>/bg_progress.tsv，出包进度同一协议「时刻\t阶段\t已完成\t总数」，
        //   开头 0、每过 1% 或 5 秒一行、末行满数；走完留着（诊断 / 判官读）
        int pfdw = openat(pfd, "bg_progress.tsv", O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
        __block FILE *pf = pfdw >= 0 ? fdopen(pfdw, "w") : NULL;
        size_t step = first.count / 100 ? first.count / 100 : 1; __block time_t last = 0; __block os_unfair_lock pmu = OS_UNFAIR_LOCK_INIT;
        void (^prog)(size_t) = ^(size_t d) { if (pf) { fprintf(pf, "%lld\t装完后台编·基础管线\t%zu\t%zu\n", (long long)time(NULL), d, (size_t)first.count); fflush(pf); last = time(NULL); } };
        prog(0);
        __block _Atomic(NSUInteger) next = 0;
        dispatch_apply((size_t)lanes, dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^(size_t lane) {
            S2ABpLane *L = [S2ABpLane new];
            NSString *stage = [stage0 stringByAppendingPathComponent:[NSString stringWithFormat:@"%zu", lane]];
            [NSFileManager.defaultManager createDirectoryAtPath:stage withIntermediateDirectories:YES attributes:nil error:nil];
            for (NSUInteger u; !atomic_load(&stop) && (u = atomic_fetch_add(&next, 1)) < units.count;) {
                NSRange r = units[u].rangeValue; NSData *fs = nil;
                for (NSUInteger i = r.location; i < NSMaxRange(r); i++) {
                    if (atomic_load(&stop) || (yield && yield())) { atomic_store(&stop, 1); break; }
                    if (swapped_now()) { atomic_store(&swapped, 1); atomic_store(&stop, 1); break; }
                    NSArray<NSString *> *c = first[i];
                    size_t d = atomic_fetch_add(&done, 1) + 1;
                    if (d % step == 0 || time(NULL) - last >= 5) { os_unfair_lock_lock(&pmu); if (d < first.count) prog(d); os_unfair_lock_unlock(&pmu); }
                    @autoreleasepool {
                        NSString *outn = [hybrid_pkg_name(c[0], c[1], c[2]) stringByAppendingString:@".mtl4archive.lzfse"];
                        if (!faccessat(pfd, outn.fileSystemRepresentation, F_OK, 0)) { atomic_fetch_add(&have, 1); continue; }
                        NSData *vs = [NSData dataWithContentsOfFile:[src stringByAppendingPathComponent:[c[4] stringByAppendingString:@".metal"]]];
                        if (!fs) fs = [NSData dataWithContentsOfFile:[src stringByAppendingPathComponent:[c[5] stringByAppendingString:@".metal"]]];
                        if (!vs || !fs) { atomic_fetch_add(&nosrc, 1); continue; }
                        char name[256], e[1024];
                        int rc = build_pipeline_pair(L, c[0].UTF8String, c[1].UTF8String, vs.bytes, vs.length, fs.bytes, fs.length,
                                                     c[2].UTF8String, c[3].length ? c[3].UTF8String : "main0", stage.fileSystemRepresentation, name, sizeof name, e, sizeof e);
                        if (rc == 0 && renameat(AT_FDCWD, [stage stringByAppendingPathComponent:@(name)].fileSystemRepresentation, pfd, name)) {
                            snprintf(e, sizeof e, "产物放进包目录失败（renameat %s）", strerror(errno)); rc = 1;
                        }
                        if (rc == 0) atomic_fetch_add(&ok, 1);
                        else {
                            atomic_fetch_add(&fail, 1);
                            os_unfair_lock_lock(&pmu); if (!fe[0]) snprintf(fe, sizeof first_err, "%s+%s：%.300s", c[0].UTF8String, c[1].UTF8String, e); os_unfair_lock_unlock(&pmu);
                        }
                    }
                }
            }
        });
        os_unfair_lock_lock(&g_vs_mu); g_vs_libs = nil; os_unfair_lock_unlock(&g_vs_mu);
        double secs = CFAbsoluteTimeGetCurrent() - t0;
        [NSFileManager.defaultManager removeItemAtPath:stage0 error:nil];
        if (atomic_load(&swapped) || swapped_now()) {   // 换包：路径上已是另一份，这一轮作废——不写 bg_stats、不删 .bg/（新包的），由新包自己起一轮
            if (pf) fclose(pf);
            close(pfd);
            if (summary) snprintf(summary, cap, "后台基础管线：包换了（%s 不再是开跑时那一份），停在 %zu/%zu 对，这一轮作废，不写统计、不动新包的清单；%ld 路、用时 %.1f 秒",
                                  pdir, (size_t)done, (size_t)first.count, lanes, secs);
            SLOG("%{public}s", summary ? summary : "pipelines bg pack swapped");
            return 5;
        }
        if (atomic_load(&stop)) {   // 让路：不写 bg_stats、不删 .bg/（已出的对下次按「已有输出」跳过）
            if (pf) fclose(pf);
            close(pfd);
            if (summary) snprintf(summary, cap, "后台基础管线：让路给出包，停在 %zu/%zu 对（编成 %zu、已有 %zu、编不成 %zu、缺源码 %zu），清单留着下次接着编；%ld 路、用时 %.1f 秒",
                                  (size_t)done, (size_t)first.count, (size_t)ok, (size_t)have, (size_t)fail, (size_t)nosrc, lanes, secs);
            SLOG("%{public}s", summary ? summary : "pipelines bg yielded");
            return 4;
        }
        prog(first.count);
        if (pf) fclose(pf);
        // 走完一遍：统计落盘（判官 / 诊断读），删 .bg/（编不成 / 缺源码的对留给运行时首遇后台现建，不无限重试）
        NSDictionary *st = @{@"n": @(first.count), @"seed_first": @(nseed), @"built": @((size_t)ok), @"had": @((size_t)have), @"fail": @((size_t)fail), @"nosrc": @((size_t)nosrc),
                             @"secs": @(secs), @"lanes": @(lanes), @"at": @((long long)time(NULL)), @"first_err": @(first_err),
                             @"step": @{@"vs_lib_us": @(atomic_load(&g_st_us[ST_VS])), @"vs_lib_n": @(atomic_load(&g_st_n[ST_VS])),
                                        @"fs_lib_us": @(atomic_load(&g_st_us[ST_FS])), @"fs_lib_n": @(atomic_load(&g_st_n[ST_FS])),
                                        @"pso_us": @(atomic_load(&g_st_us[ST_PSO])), @"pso_n": @(atomic_load(&g_st_n[ST_PSO])),
                                        @"archive_us": @(atomic_load(&g_st_us[ST_AR])), @"archive_n": @(atomic_load(&g_st_n[ST_AR]))}};
        // 经目录句柄落 bg_stats、删 .bg/：先写临时文件再 renameat；.bg/ 先 renameat 成 .bg.done 再按句柄的当前路径删
        NSString *stmp = [NSTemporaryDirectory() stringByAppendingPathComponent:[NSString stringWithFormat:@"s2a_bg_stats_%d.json", getpid()]];
        if ([[NSJSONSerialization dataWithJSONObject:st options:0 error:nil] writeToFile:stmp atomically:YES]) renameat(AT_FDCWD, stmp.fileSystemRepresentation, pfd, "bg_stats.json");
        char live[PATH_MAX];
        if (!fcntl(pfd, F_GETPATH, live)) {
            NSString *gone = [@(live) stringByAppendingPathComponent:@".bg.done"];
            [NSFileManager.defaultManager removeItemAtPath:gone error:nil];
            if (!renameat(pfd, ".bg", pfd, ".bg.done") && !fcntl(pfd, F_GETPATH, live))
                [NSFileManager.defaultManager removeItemAtPath:[@(live) stringByAppendingPathComponent:@".bg.done"] error:nil];
        }
        close(pfd);
        if (summary) snprintf(summary, cap, "后台基础管线：清单 %zu 对（种子在前 %zu 对），编成 %zu、已有 %zu、编不成 %zu、缺源码 %zu；%ld 路、用时 %.1f 秒%s%s",
                              (size_t)first.count, (size_t)nseed, (size_t)ok, (size_t)have, (size_t)fail, (size_t)nosrc, lanes, secs, first_err[0] ? "；首条报错 " : "", first_err);
        SLOG("%{public}s", summary ? summary : "pipelines bg done");
    }
    return 0;
}

int s2a_onphone_pipelines_bg_run(const char *pdir, const char *seed_dir, int (*yield)(void), char *summary, size_t cap) {
    if (summary && cap) summary[0] = 0;
    if (!pdir || ![NSFileManager.defaultManager fileExistsAtPath:[@(pdir) stringByAppendingPathComponent:@".bg/plan.tsv"]]) return 1;
    if (pthread_mutex_trylock(&g_bg_mu)) return 3;
    int rc = bg_run_locked(pdir, seed_dir, yield, summary, cap);
    pthread_mutex_unlock(&g_bg_mu);
    return rc;
}

// ---- 编译路数控制器的宿主探针（graphics/tools/direct/dsh/batch/MetalBackend.cs Metal.PhoneLanes，DshApi 每次出库开头 dlsym 取）----
// out[0] = App 自己离内存上限的余量（MB）：iOS os_proc_available_memory（jetsam 上限 − 本进程 phys_footprint）；
//   Mac 替身（判官）按手机上限 S2A_E2E_CAP_MB（缺省 3500，同判官 CAP_MB）减本进程 phys_footprint。
// out[1] = 整机可用（MB）：host_statistics64 空闲 + 非活跃 + 预读 + 可清除——编译服务 MTLCompilerService 是独立进程，内存不算进 App 的上限，吃的是这里。
int s2a_onphone_mem_probe(long long out[2]) {
    out[0] = out[1] = 0;
#if TARGET_OS_IPHONE
    out[0] = (long long)(os_proc_available_memory() >> 20);
#else
    task_vm_info_data_t vi; mach_msg_type_number_t vn = TASK_VM_INFO_COUNT;
    const char *cap = getenv("S2A_E2E_CAP_MB");
    if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&vi, &vn) == KERN_SUCCESS)
        out[0] = (cap && atoll(cap) > 0 ? atoll(cap) : 3500) - (long long)(vi.phys_footprint >> 20);
#endif
    vm_statistics64_data_t vs; mach_msg_type_number_t m = HOST_VM_INFO64_COUNT; vm_size_t pg = 0;
    if (host_page_size(mach_host_self(), &pg) == KERN_SUCCESS && host_statistics64(mach_host_self(), HOST_VM_INFO64, (host_info64_t)&vs, &m) == KERN_SUCCESS)
        out[1] = (long long)((((uint64_t)vs.free_count + vs.inactive_count + vs.speculative_count + vs.purgeable_count) * (uint64_t)pg) >> 20);
    return 0;
}
// 本机核数（路数上限）：activeProcessorCount（A19 Pro = 2 性能 + 4 能效 = 6；编译在服务进程里，能效核也分担）。Mac 替身认 S2A_E2E_CORES 模拟手机
int s2a_onphone_cpu_cores(void) {
#if !TARGET_OS_IPHONE
    const char *c = getenv("S2A_E2E_CORES"); if (c && atoi(c) > 0) return atoi(c);
#endif
    return (int)NSProcessInfo.processInfo.activeProcessorCount;
}

#ifdef S2A_OPS_STANDALONE
int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc < 2) {
            fprintf(stderr, "用法：%s <命令> [参数]\n", argv[0]);
            fprintf(stderr, "  check <探针文件>          D 路探测\n");
            fprintf(stderr, "  warm <输出目录>            预热对\n");
            return 2;
        }
        if (!strcmp(argv[1], "check")) {
            int r = s2a_dsh_check(argc > 2 ? argv[2] : NULL);
            printf("check=%d\n", r);
            return r ? 0 : 1;
        }
        if (!strcmp(argv[1], "warm")) {
            if (argc < 3) { fprintf(stderr, "缺输出目录\n"); return 2; }
            char e[1024] = {0};
            int r = s2a_onphone_build_warm_pair(argv[2], e, sizeof e);
            printf("warm=%d %s\n", r, e);
            return r;
        }
    }
    return 2;
}
#endif   // S2A_OPS_STANDALONE
#endif   // !TARGET_OS_TV
