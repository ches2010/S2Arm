// 手机出包的进程内直连出库入口（P2-b）：dsh 翻译器 + 出库调度（graphics/tools/direct/dsh/batch）编进本 NativeAOT 库，
// Metal 编译改经宿主回调（D 路：App 里 newLibraryWithSource + 私有 serializeToURL:error:，见 ios/onphone_pack_shader.h），
// 不起 xcrun、不起任何子进程（iOS 上 fork / exec 不可用）。
//
// int s2a_dsh_build_main(int argc, const char **argv, const char *log_path, const char *err_path)
//   参数面 = 命令行 dsh_batch（含首词 build，不含程序名；与 s2a_nx_unpack_main 同一约定）。--no-mac 固定打开（手机只编 iOS 库，要 --iosout），
//   翻译并行度上限本机核数；Metal 编译路数由 Metal.PhoneLanes 按核数与实时余量（宿主探针 s2a_onphone_mem_probe / s2a_onphone_cpu_cores）定、段内调。
//   log_path / err_path：本次调用的标准输出 / 标准错误（覆盖写；同路径 = 合一个文件；NULL = 照旧写进程 Console）。
//   返回 0 = 出库成功；1 = 失败（同命令行口径）；3 = D 路失效（宿主回调返回 2）。
//   **3 不是出库成功**：设计页 §4 的兜底在上层——按这个码 + 输出里以「[直连库] D 失效：」开头的那一行，走「运行时现编空直连库」
//   （runtime_only_lib.py 同款：库种类 0 的段全缺、表照出、照常换进位；打 onphonePack.shader.dFallback 具名日志、direct_gap 记一行）。
//
// void s2a_dsh_lib_set_metal_cb(s2a_metal_compile_cb cb)
//   注册宿主回调（签名同 ios/onphone_pack_shader.h 的 typedef：MSL → 库文件路径；0 成功 / 1 编译失败 / 2 D 失效）。
//   不调也能用：每次出库开头若还没注册，就 dlsym(RTLD_DEFAULT, "s2a_onphone_shader_compile_cb_get") 取 App 里那份实现
//   （onphone_pack_shader.m 已导出，宿主不用改代码）。两条路都不通 → 试编报红、返回 1，不静默出一个没有着色器库的包。
//   源码存件目录同样每次出库开头 dlsym(RTLD_DEFAULT, "s2a_onphone_shader_capture_dir") 取（宿主经 s2a_onphone_shader_capture_msl 设），
//   设了就把每份 iOS 库的 MSL 按库字节 sha256 存件（Build.cs Metal.KeepSrc），管线段要源码。
//
// 不可并发调用（Build / Metal 的静态状态是进程级的），同 s2a_nx_unpack_main。
using System;
using System.IO;
using System.Runtime.InteropServices;
using System.Text;

static unsafe class NxDshApi
{
    static readonly IntPtr RTLD_DEFAULT = new(-2);
    [DllImport("libSystem.dylib", EntryPoint = "dlsym")] static extern IntPtr dlsym(IntPtr handle, string symbol);

    [UnmanagedCallersOnly(EntryPoint = "s2a_dsh_lib_set_metal_cb")]
    static void SetMetalCb(IntPtr cb) => Metal.SetPhoneCb(cb);

    /// <summary>Metal 编译器的实际身份（CallbackMetal.Desc：「dshb-d 1 / &lt;RID&gt;」）写进 buf（含结尾 0）→ 写入长度（不含 0）；0 = buf 不够。
    /// 手机出包的工具核对（dmsh_chain.py tools_now 的 metal_macosx / metal_iphoneos）要这个值：设备上没有 xcrun 可问</summary>
    [UnmanagedCallersOnly(EntryPoint = "s2a_dsh_metal_ident")]
    static int MetalIdent(byte* buf, int n)
    {
        var s = System.Text.Encoding.UTF8.GetBytes(Metal.IdentDesc);
        if (buf == null || n <= s.Length) return 0;
        for (int i = 0; i < s.Length; i++) buf[i] = s[i];
        buf[s.Length] = 0;
        return s.Length;
    }

    /// <summary>App 里的 D 路实现（onphone_pack_shader.m 的 s2a_onphone_shader_compile_cb_get → s2a_metal_compile_impl）</summary>
    static IntPtr AutoWire()
    {
        try
        {
            var p = dlsym(RTLD_DEFAULT, "s2a_onphone_shader_compile_cb_get");
            if (p == IntPtr.Zero) return IntPtr.Zero;
            return ((delegate* unmanaged<IntPtr>)p)();
        }
        catch { return IntPtr.Zero; }   // 单测 / 没链宿主那段时取不到：等调用方显式注册
    }

    /// <summary>宿主设的源码存件目录（onphone_pack_shader.m 的 s2a_onphone_shader_capture_dir；没有这个符号或没设 → null，不存件）</summary>
    static string SrcDir()
    {
        try
        {
            var p = dlsym(RTLD_DEFAULT, "s2a_onphone_shader_capture_dir");
            return p == IntPtr.Zero ? null : Marshal.PtrToStringUTF8(((delegate* unmanaged<IntPtr>)p)());
        }
        catch { return null; }
    }

    [UnmanagedCallersOnly(EntryPoint = "s2a_dsh_build_main")]
    static int BuildMain(int argc, byte** argv, byte* logPath, byte* errPath)
    {
        var a = new string[argc];
        for (int i = 0; i < argc; i++) a[i] = Marshal.PtrToStringUTF8((IntPtr)argv[i]) ?? "";
        string lp = logPath == null ? null : Marshal.PtrToStringUTF8((IntPtr)logPath);
        string ep = errPath == null ? null : Marshal.PtrToStringUTF8((IntPtr)errPath);
        TextWriter so = Console.Out, se = Console.Error, o = null, e = null;
        try
        {
            if (lp != null) { o = new StreamWriter(lp, false, new UTF8Encoding(false)) { AutoFlush = true, NewLine = "\n" }; Console.SetOut(o); }
            if (ep != null) { e = ep == lp ? o : new StreamWriter(ep, false, new UTF8Encoding(false)) { AutoFlush = true, NewLine = "\n" }; Console.SetError(e); }
            if (!Metal.HasPhoneCb) Metal.SetPhoneCb(AutoWire());
            Metal.SrcDir = SrcDir();   // 管线段的源码存件（Metal.KeepSrc）：宿主设了目录才存
            // 编译路数控制器的宿主探针（ios/onphone_pack_shader.m）：余量（App / 整机，MB）与本机核数；取不到按 2 路、核数取 .NET 的
            Metal.PhoneLanes.Wire(dlsym(RTLD_DEFAULT, "s2a_onphone_mem_probe"), dlsym(RTLD_DEFAULT, "s2a_onphone_cpu_cores"));
            Build.Phone = true;
            if (a.Length >= 1 && a[0] == "--metal-probe")   // 抽取前先试编（direct_lib.py，同命令行 Program.cs --metal-probe）：编译走宿主回调（Metal.PhoneProbeOnly）
            {
                int li = Array.IndexOf(a, "--lock"); if (li > 0 && li + 1 < a.Length) Metal.LockPath = a[li + 1];
                string why = Metal.PhoneProbeOnly();
                Console.WriteLine(why ?? "metal probe ok"); return why == null ? 0 : 1;
            }
            if (a.Length < 1 || a[0] != "build") { Console.Error.WriteLine("[RED] s2a_dsh_build_main 只接 build / --metal-probe（参数面同命令行 dsh_batch）"); return 1; }
            try { return Build.Entry(a[1..]); }
            catch (Exception ex)   // 整份异常（内层异常与调用栈）：12-09 Mac 判官一款大型 3D 游戏只打 Message 看不出是哪一处分配越了托管堆硬上限
            { var gi = GC.GetGCMemoryInfo(); var g = gi.GenerationInfo.ToArray(); string Gen(int i) => i < g.Length ? $"{g[i].SizeAfterBytes >> 20}（碎片 {g[i].FragmentationAfterBytes >> 20}）" : "—";
              Console.Error.WriteLine($"[RED] 直连出库出错：{ex.GetType().Name}：{ex.Message}（托管堆 {gi.HeapSizeBytes >> 20} MB / 硬上限 {gi.TotalAvailableMemoryBytes >> 20} MB；上次 GC 后 2 代 {Gen(2)}、大对象堆 {Gen(3)}、固定 {Gen(4)} MB）\n{ex}"); return 1; }
        }
        finally
        {
            Console.Out.Flush(); Console.Error.Flush();
            Console.SetOut(so); Console.SetError(se);
            if (e != null && e != o) e.Dispose();
            o?.Dispose();
            Metal.SetPhoneCb(IntPtr.Zero); Metal.SrcDir = null; Build.Phone = false; Metal.PhoneLanes.Wire(IntPtr.Zero, IntPtr.Zero);
        }
    }
}
