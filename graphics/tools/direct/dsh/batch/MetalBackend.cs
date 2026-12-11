// Metal 编译后端（P2-b 手机出包）：整条出库链里唯一一处「把一份 MSL 编成库字节」的抽象点。
//   Mac / Windows 出包：SubprocessMetal —— 起 xcrun metal / metallib（Windows 是 Apple 官方 metal.exe / metallib.exe）子进程，
//     编译约定、预编头、编不过重试、限时与错误分类全部原样搬过来，产物逐字节不变；
//   手机 App 内出包：CallbackMetal —— 回调宿主进程里的实现（newLibraryWithSource + 私有 serializeToURL:error:，见 ios/onphone_pack_shader.h 的
//     s2a_metal_compile_cb），手机上没有子进程可用，Metal 编译在 App 进程内完成（设计页 §1 第 ④ 行）。
// 只有「怎么编」分叉：缓存寻址（Metal.Compile 的键）、并发闸（Gate）、批调度（Unity）、反射里记的编译约定（chain_metal 本来就是规范配方、
// 不随实际编译器变，Windows 工具同此）都还在这一个地方，两个实现不各抄一份。
using System;
using System.Collections.Generic;
using System.IO;
using System.Linq;
using System.Runtime.InteropServices;
using System.Security.Cryptography;
using System.Text;
using System.Threading;

static partial class Metal
{
    /// <summary>D 路失效（宿主回调返回 2：serializeToURL 不响应 / 序列化失败 / 读回失败）。整次出库停，不当成「这一支编不过」：
    /// 设计页 §4 的兜底由上层（出库编排）走「运行时现编空直连库」，这里只负责让上层知道（入口退 3 + 一行具名标记）。</summary>
    internal sealed class DFailError : Exception { public DFailError(string m) : base(m) { } }

    /// <summary>编译一条 MSL 的那一步。缓存、闸、调度不在实现里</summary>
    internal interface IMetalBackend
    {
        /// <summary>开编前试编：null = 能用；否则一行【红】原因（调用方整次停，同 #840 的用意）</summary>
        string Probe();
        /// <summary>进缓存键的编译器身份：同 MSL、不同编译器 / 不同编译路径不能互相拿库</summary>
        byte[] Ident();
        /// <summary>编一份 MSL（UTF-8 字节，name 是源文件名不带 .metal）→ 库字节；编不过抛 CompileError，D 路失效抛 DFailError</summary>
        byte[] Compile(byte[] src, string name);
    }

    /// <summary>命令行编译器（xcrun metal / metallib）：原有行为，逐字节不变</summary>
    sealed class SubprocessMetal : IMetalBackend
    {
        readonly string T0, Sdk, Rec; readonly string[] Cmd;
        public SubprocessMetal(string target, string[] cmd, string rec, string sdk) { T0 = target; Cmd = cmd; Rec = rec; Sdk = sdk; }
        public string[] CmdLine => Cmd;
        public string SdkName => Sdk;
        public string Probe() => Metal.Probe(T0, Cmd, Sdk);
        public byte[] Ident() => SHA256.HashData(Encoding.UTF8.GetBytes("dshb-mtl 2\0" + Rec + "\0" + CompilerId(Sdk)));
        public byte[] Compile(byte[] src, string name)   // 原 Metal.Compile 的编译段原样搬来：预编头 → 编不过去掉重编一次 → 环境类错误整次停 → 逐支编不过只记这一支
        {
            var dir = Path.Combine(Work, $"{T0}-{Guid.NewGuid():N}"); Directory.CreateDirectory(dir);
            string m = Path.Combine(dir, name + ".metal"), air = Path.Combine(dir, name + ".air"), lib = Path.Combine(dir, name + ".metallib");
            File.WriteAllBytes(m, src);
            bool withPch = false;
            try
            {
                for (int attempt = 1; ; attempt++)
                {
                    var pre = attempt == 1 && Pch.TryGetValue(T0, out var p) ? p : Array.Empty<string>();   // 第二次不带预编头（见 BuildPch 注）
                    if (attempt == 1) withPch = pre.Length > 0;
                    int rc; string err;
                    try
                    {
                        (rc, err) = Exec(Native(Cmd).Concat(pre).Concat(new[] { m, "-o", air }).ToArray(), Limit(src.Length));
                        if (rc == 0) (rc, err) = Exec(Tool(Sdk, "metallib", air, "-o", lib), Limit(src.Length));
                    }
                    catch (CompileTimeout)   // 超时不重编第二遍（再等一个限时也一样停不下来）：交给调用方——编批库拆成逐支编，逐支仍超时的留给设备首遇
                    {
                        St.AddOrUpdate(T0 + " failed", 1, (_, v) => v + 1); St.AddOrUpdate(T0 + " timeout", 1, (_, v) => v + 1);
                        throw;
                    }
                    if (rc == 0)
                    {
                        if (attempt == 1 && withPch) St.AddOrUpdate(T0 + " pch ok", 1, (_, v) => v + 1);
                        if (attempt == 2) St.AddOrUpdate(T0 + " retried", 1, (_, v) => v + 1);
                        if (attempt == 2 && withPch && St.AddOrUpdate(T0 + " pch failed", 1, (_, v) => v + 1) >= PchTrip && St.GetValueOrDefault(T0 + " pch ok") == 0 && Pch.TryRemove(T0, out _))
                            Note($"🟡 {T0} 预编头连续 {PchTrip} 支带着编不过、去掉才编成，一支带着编成的都没有：本次出库不再带预编头（免得每支编两遍）");
                        break;
                    }
                    var bad = EnvProblem() ?? DiskFull(err) ?? OpenFail(err);
                    if (bad != null) throw new InvalidOperationException($"Metal 编译环境坏了（{bad}），不是这支着色器编不过");
                    if (attempt == 2)
                    {
                        // 逐支编不过只记这一支，不在这里整次停（审计 P1-150：原先「连败 64 支、编成 0」就停，热缓存上复用几千支照样被停掉整份直连库）。
                        //   编译器整体用不了由编库收尾 Tally 的「编成 + 复用 = 0」判；环境类（盘满 / 打不开文件 / 工作区没了）上面已整次停
                        St.AddOrUpdate(T0 + " failed", 1, (_, v) => v + 1);
                        throw new CompileError(CompilerWhy(err) ?? $"exit status {rc}: {err.Trim()} (Command '{string.Join(' ', Cmd)} {m} -o {air}')");   // 原话放前面：汇总只留前 160 字符，命令回显占满就看不到原因（#165）
                    }
                }
                return File.ReadAllBytes(lib);
            }
            finally { try { Directory.Delete(dir, true); } catch { } }
        }
    }

    /// <summary>宿主回调（s2a_metal_compile_cb）：手机 / App 进程内现编，D 路私有序列化写库文件</summary>
    internal sealed unsafe class CallbackMetal : IMetalBackend
    {
        // 与 ios/onphone_pack_shader.h 的 typedef 同签名：0 成功 / 1 编译失败 / 2 D 失效（含读回失败）
        internal delegate* unmanaged<byte*, nuint, byte*, nuint, byte*, nuint, int> Cb;
        internal CallbackMetal(IntPtr cb) { Cb = (delegate* unmanaged<byte*, nuint, byte*, nuint, byte*, nuint, int>)cb; }
        // 缓存身份 = 平台 + 「D 路私有序列化」格式号（设计页 §2 / §9）：设备上的库字节与 Mac 的 xcrun 产物天然不同，换个格式号 / 平台就不许拿旧库。
        //   格式号在改编译选项（MTLCompileOptions）、改序列化路径、改读回判据、改缓存条目内容（如加 src 字段）时加一
        //   1 → 2（a3b5c987b）：Compile 新编时 src 随 lib 一起入仓（Build.cs Metal.KeepSrc），老条目整体作废，新条目一律带 src
        //   2 → 3（12-10）：手机回调的编译选项改成同 Mac iOS 链的约定（Metal 3.2、relaxed 数学、保 invariance，ios/onphone_pack_shader.m pack_msl_opts），旧库作废重编
        const int DFormat = 3;
        public byte[] Ident() => SHA256.HashData(Encoding.UTF8.GetBytes($"dshb-d {DFormat}\0{RuntimeInformation.RuntimeIdentifier}\0"));
        /// <summary>缓存身份的原文（手机出包的工具身份：dmsh_chain.py tools_now 的 metal_macosx / metal_iphoneos 用这句，经 s2a_dsh_metal_ident 交给 Python）</summary>
        internal static string Desc => $"dshb-d {DFormat} / {RuntimeInformation.RuntimeIdentifier}";
        public string Probe()
        {
            if (Cb == null) return "[RED] 手机出包的 Metal 编译回调没注册（s2a_dsh_lib_set_metal_cb / s2a_onphone_shader_compile_cb_get 都没接上）：手机上不翻译编译了";
            try { Compile(Encoding.UTF8.GetBytes(ProbeMsl), "s2a_probe"); return null; }
            catch (DFailError e) { DFailed = true; DFailWhy = e.Message; return null; }   // D 路不可用由 Build 收尾按退出码 3 报，不在这里当失败
            catch (CompileError e) { return $"[RED] 手机上编不了一支最小着色器（D 路）：{e.Message}；先修好 App 的 Metal 再出包，没开始翻译编译"; }
        }
        public byte[] Compile(byte[] src, string name)
        {
            var dir = Path.Combine(Work, $"d-{Guid.NewGuid():N}"); Directory.CreateDirectory(dir);
            string outPath = Path.Combine(dir, name + ".metallib");
            var errb = stackalloc byte[1024];
            IntPtr outp = Marshal.StringToCoTaskMemUTF8(outPath);
            int rc;
            try
            {
                fixed (byte* p = src)
                    rc = Cb(p, (nuint)src.Length, (byte*)outp, (nuint)(Encoding.UTF8.GetByteCount(outPath) + 1), errb, 1024);
            }
            finally { Marshal.FreeCoTaskMem(outp); }
            errb[1023] = 0;
            string why = Marshal.PtrToStringUTF8((IntPtr)errb) ?? "";
            if (rc != 0)
            {
                try { Directory.Delete(dir, true); } catch { }
                if (rc == 2) throw new DFailError(why.Length > 0 ? why : "宿主回调返回 2（D 路失效）");
                throw new CompileError(rc == 1 ? (why.Length > 0 ? why : "宿主回调返回 1（编译失败）") : $"宿主回调返回 {rc}：{why}");
            }
            try
            {
                if (!File.Exists(outPath)) throw new CompileError("宿主回调返回 0 却没写出 " + Path.GetFileName(outPath));
                return File.ReadAllBytes(outPath);
            }
            finally { try { Directory.Delete(dir, true); } catch { } }
        }
    }

    // ---- 手机模式的进程级状态 ----
    /// <summary>手机出包模式（由 InitPhone 置位）：编译路数归 PhoneLanes 控制器管（整次出库一个），Mac 那套 LiveLanes / Widen 不另放宽</summary>
    internal static bool FixedLanes;
    /// <summary>手机：Widen 不另放宽（控制器已在按余量调）</summary>
    internal sealed class NoWiden : IDisposable { public void Dispose() { } }

    /// <summary>手机编译路数控制器（按机型与实时余量定，不写死）。
    /// 编译在 MTLCompilerService（独立进程，本进程只对应一个、各路在它里面并行）里跑：它的内存不算进 App 的 jetsam 上限，但吃整机内存，
    ///   整机紧了它先被杀、编译报 XPC 中断。所以两条约束：
    ///   ① 整机可用（宿主探针 host_statistics64 空闲 + 非活跃 + 预读 + 可清除）的一半里放得下「服务底座 + 路数 × 每路」
    ///      （12-09 Mac 判官实测：1 路约 430 MB、4 路约 1.07 GB → 底座约 215、每路约 215 MB；S2A_PHONE_MCS_BASE_MB / S2A_PHONE_MCS_LANE_MB 可改）；
    ///   ② App 自己的余量（iOS os_proc_available_memory；Mac 替身 = 3500 − 本进程 phys_footprint）低于 S2A_PHONE_APP_RESERVE_MB（缺省 600）时收到 1 路：
    ///      每路在本进程只多一份 ≤0.5 MB 批源码，路数不是 App 足迹的大头，余量紧时让本进程的翻译先过去。
    ///   上限本机核数（宿主探针 s2a_onphone_cpu_cores：activeProcessorCount——A19 Pro 2 性能核 + 4 能效核，编译在服务进程里能效核也分担）。
    /// 每 S2A_LANE_GROW_S（缺省 5）秒重算：要放宽当场放 1 个闸位；要收窄起一个后台等闸位扣住（正在编的那路编完才真收），路数变了记一行。</summary>
    internal static unsafe class PhoneLanes
    {
        static delegate* unmanaged<long*, int> s_probe;
        static int s_cores, s_lanes, s_held, s_pending, s_cancel, s_max, s_min = int.MaxValue;
        static Timer s_timer; static readonly object Mu = new();
        static long s_ceilUntil; static int s_ceil = int.MaxValue;   // 编译服务被杀后压住的路数上限与到期时刻（Environment.TickCount64）
        static int Env(string n, int d) => int.TryParse(Environment.GetEnvironmentVariable(n), out var v) && v > 0 ? v : d;
        /// <summary>宿主探针（DshApi 每次出库开头 dlsym 取；取不到 = 0）</summary>
        internal static void Wire(IntPtr probe, IntPtr cores)
        {
            s_probe = (delegate* unmanaged<long*, int>)probe;
            s_cores = cores == IntPtr.Zero ? 0 : ((delegate* unmanaged<int>)cores)();
        }
        internal static int Cores => s_cores > 0 ? s_cores : Environment.ProcessorCount;
        /// <summary>(App 余量 MB, 整机可用 MB)；读不到 (0, 0)</summary>
        internal static (long App, long Sys) Probe()
        {
            if (s_probe == null) return (0, 0);
            long* b = stackalloc long[2]; b[0] = b[1] = 0;
            return s_probe(b) == 0 ? (b[0], b[1]) : (0, 0);
        }
        /// <summary>此刻该开几路与依据</summary>
        internal static int Target(out string why)
        {
            var (app, sys) = Probe();
            int cores = Cores, bas = Env("S2A_PHONE_MCS_BASE_MB", 215), lane = Env("S2A_PHONE_MCS_LANE_MB", 215), rsv = Env("S2A_PHONE_APP_RESERVE_MB", 600);
            if (app <= 0 && sys <= 0) { why = "宿主探针读不到余量，按 2 路"; return Math.Min(cores, 2); }
            int bySys = sys > 0 ? (int)Math.Max(1, (sys / 2 - bas) / lane) : cores;
            int byApp = app < rsv ? 1 : cores;   // 探针在：App 余量 ≤ 0（已超上限）也算紧
            int t = Math.Clamp(Math.Min(bySys, byApp), 1, cores);
            why = $"App 余量 {app} MB、整机可用 {sys} MB（一半按服务底座 {bas} + 每路 {lane} MB 算 {bySys} 路；App 余量{(byApp == 1 ? $"低于 {rsv} MB 收到 1 路" : "够")}），上限 {cores} 核";
            return t;
        }
        /// <summary>开局路数（InitPhone 建闸用）并起控制计时器</summary>
        internal static int Start()
        {
            int t = Target(out var why);
            lock (Mu) { s_lanes = t; s_held = s_pending = s_cancel = 0; s_max = t; s_min = t; s_ceil = int.MaxValue; s_ceilUntil = 0; }
            Build.Say($"[直连库] 手机编译路数：开局 {t} 路（{why}）");
            int sec = Env("S2A_LANE_GROW_S", 5);
            s_timer = new Timer(_ => Tick(), null, sec * 1000, sec * 1000);
            return t;
        }
        internal static int Lanes { get { lock (Mu) return s_lanes; } }
        static void Tick()
        {
            int t = Target(out var why), from;
            lock (Mu)
            {
                if (Environment.TickCount64 < s_ceilUntil && t > s_ceil) { t = s_ceil; why += $"；编译服务被杀过，{(s_ceilUntil - Environment.TickCount64) / 1000} 秒内不超过 {s_ceil} 路"; }
                if (s_timer == null || t == s_lanes) return;
                from = s_lanes;
                Resize(t);
                Cur = s_lanes; s_max = Math.Max(s_max, t); s_min = Math.Min(s_min, t);
            }
            Build.Say($"[直连库] 手机编译路数：{from} → {t} 路（{why}）");
        }
        /// <summary>编译服务被杀（XPC 中断）：降一路、压住 60 秒（S2A_PHONE_KILLED_HOLD_S）不放宽，打一行【黄】带当时路数与整机余量。→ 降后的路数</summary>
        internal static int Killed(string err)
        {
            var (app, sys) = Probe(); int from, to;
            lock (Mu)
            {
                from = s_lanes; to = Math.Max(1, s_lanes - 1);
                if (s_timer != null && to < s_lanes) { Resize(to); Cur = s_lanes; s_min = Math.Min(s_min, to); }
                s_ceil = to; s_ceilUntil = Environment.TickCount64 + Env("S2A_PHONE_KILLED_HOLD_S", 60) * 1000L;
            }
            Build.Say($"[直连库] 【黄】编译服务被杀（{err.Split('\n')[0][..Math.Min(160, err.Split('\n')[0].Length)]}）：当时 {from} 路、App 余量 {app} MB、整机可用 {sys} MB；降到 {to} 路，重试这一批");
            return to;
        }
        static void Resize(int t)   // 持 Mu 调
        {
            if (t > s_lanes)
            {
                // 先撤还没落定的收窄（那几个后台等位拿到闸位后当场还回），不够的再放闸位；扣住的闸位也在这里还
                int up = t - s_lanes, c = Math.Min(up, s_pending - s_cancel), r = up - c, back = Math.Min(r, s_held);
                s_cancel += c; s_held -= back; if (r > 0) Gate.Release(r); s_lanes = t;
            }
            else
            {
                int down = s_lanes - t; s_lanes = t; s_pending += down;
                for (int i = 0; i < down; i++) System.Threading.Tasks.Task.Run(() =>
                {
                    Gate.Wait();
                    lock (Mu) { s_pending--; if (s_cancel > 0) { s_cancel--; Gate.Release(); } else s_held++; }
                });
            }
        }
        /// <summary>宿主回调的报错是不是编译服务进程没了（XPC 中断 / 失效），不是源码编不过</summary>
        internal static bool IsServiceKilled(string err) =>
            err != null && (err.Contains("XPC_ERROR_CONNECTION_INTERRUPTED", StringComparison.Ordinal) || err.Contains("XPC_ERROR_CONNECTION_INVALID", StringComparison.Ordinal)
                            || err.Contains("Connection interrupted", StringComparison.OrdinalIgnoreCase) || err.Contains("Compiler encountered an internal error", StringComparison.Ordinal));
        /// <summary>出库收尾：停计时器、等收窄中的后台扣位落定，路数归还（下一次出库从零起）</summary>
        internal static void Stop()
        {
            Timer t; lock (Mu) { t = s_timer; s_timer = null; }
            t?.Dispose();
            if (t == null) return;
            for (int i = 0; i < 2000 && Volatile.Read(ref s_pending) > 0; i++) Thread.Sleep(5);
            lock (Mu) { if (s_held > 0) Gate.Release(s_held); s_held = 0; Cur = 0; }
            Build.Say($"[直连库] 手机编译路数：本次 {s_min}–{s_max} 路，收尾时 {s_lanes} 路");
        }
    }
    /// <summary>D 路已失效：之后每支直接抛 DFailError，不再进宿主（一次出包里 D 坏了，后面几千支的判定都一样）</summary>
    internal static volatile bool DFailed;
    internal static string DFailWhy;
    static IntPtr s_phoneCb;

    /// <summary>宿主回调注册（C 入口转进来；cb = 0 表示注销）</summary>
    internal static void SetPhoneCb(IntPtr cb) => s_phoneCb = cb;
    internal static bool HasPhoneCb => s_phoneCb != IntPtr.Zero;
    /// <summary>手机出包的工具身份（见 CallbackMetal.Desc）：经 s2a_dsh_metal_ident 交给 Python 的 dmsh_chain.py tools_now</summary>
    internal static string IdentDesc => CallbackMetal.Desc;

    /// <summary>手机模式：只有 iOS 一个目标，改走宿主回调。返回 null = 可用；否则一行【红】原因。
    /// 不建预编头（那是 clang 的事）、不试编命令行编译器；闸的路数交 PhoneLanes（按核数与实时余量，段内调）。
    ///   原先闸固定 1，假设「Metal 编设备内部自己并行」：实测不成立，一次 newLibraryWithSource 只吃一个核，串行提交时编译服务 CPU 约 64%、
    ///   一款大型 3D 游戏 编批库 3614 MB 源码单路约 40 分钟；同一进程 4 路并发提交同 48 份批源码墙钟 31→9.9 秒（12-09 Mac 判官）。编译在 MTLCompilerService 进程里跑，
    ///   本进程每路只多拿一份 ≤0.5 MB 批源码（DMSH_UNITY_BATCH_MB），不进本进程足迹大头。</summary>
    internal static string InitPhone(string work, int jobs)
    {
        _ = jobs;   // 路数不再按 -j 固定：PhoneLanes 按机型核数与实时余量定、段内调
        Work = work; Gate = new SemaphoreSlim(0); FixedLanes = true;
        int lanes = PhoneLanes.Start(); Cap = lanes; Cur = lanes; Gate.Release(lanes);
        var b = new CallbackMetal(s_phoneCb);
        if (b.Probe() is { } why) return why;
        T["ios"] = (b, b.Ident());
        if (DFailed) Note($"[直连库] D 路不可用（试编即失效）：{DFailWhy}；库段不编，交上层走运行时现编兜底（设计页 §4）");
        return null;
    }

    /// <summary>手机模式的只试编（s2a_dsh_build_main --metal-probe，同命令行 ProbeOnly 的参数面与输出）：经宿主回调编同一份 ProbeMsl。
    /// 命令行版起 xcrun 子进程，手机上不能用；D 路失效同 InitPhone 不算失败（留给出库收尾按退出码 3 兜底），本次试编不改进程级 DFailed。→ null 正常 / 一行【红】原因</summary>
    internal static string PhoneProbeOnly()
    {
        bool df = DFailed; string dw = DFailWhy;
        Work = Path.Combine(Path.GetTempPath(), $"dshb_probe_{Environment.ProcessId}_{Guid.NewGuid():N}"); Directory.CreateDirectory(Work);
        try { return new CallbackMetal(s_phoneCb).Probe(); }
        finally { DFailed = df; DFailWhy = dw; try { Directory.Delete(Work, true); } catch { } }
    }
}
