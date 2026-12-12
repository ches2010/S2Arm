# pack/targets/ohos —— 鸿蒙游戏包（补齐上游引用的断点）

上游 `ohos/tools/emu/README.md` 早就引用了 `pack/targets/ohos/cli.py`，但目录一直没有落地。
这里补齐它：**改写（S2A_TARGET=ohos）→ 已签名模块载体 → 未压缩 tar** 一条命令。

## 前置

| 项 | 要求 |
|---|---|
| 输入 | **已解包的产物根**：`exefs/`（main + main.npdm + sdk/subsdk\*）与 `romfs/`。解包用你出安卓/iOS 包时的同一套 `pack/nx_unpack/`，本目录不碰 dump、不碰密钥 |
| OHOS native SDK | 含 `llvm/bin/clang` 与 `llvm/bin/ld.lld`；`--native-sdk` 或 `$OHOS_SDK` 或模拟器缓存 `~/.cache/s2arm-ohos-emu/sdk/26.0.0/native` |
| 改写器依赖 | 钉版 Capstone 5.0.7 / LZ4 4.4.5 源码；`$S2A_REWRITER_DEPS`、本树 `build/rewriter-deps`、`~/.s2arm/run/s2arm/deps/rewriter-deps` 任一完整即可，否则脚本自动跑 `runtime/rewriter/prepare_deps.py` 下载 |
| 工具链 | Python 3.10+、CMake 3.18+、C 编译器（编 `s2a-rewrite`） |

## 用法

```bash
python3 pack/targets/ohos/cli.py \
  --root <产物根>              # 含 exefs/ 与 romfs/
  --key my-game               # 导入 key
  --version 1.0.0 \
  [--title-id 01007EF00011E000]   # 缺省从 exefs/main.npdm 的 ACI0 读
  [--icon cover.jpg]              # 缺省用 romfs 里的 icon.jpg
  [--aspect 53:33] [--patch fps=60] \
  [--modules main,subsdk0] \
  [--native-sdk <SDK>] [--out out/] [--split-bytes 1073741824] \
  [--no-widen] [--dry-run]
```

`--dry-run` 只打印将要执行的命令（我用假产物根验过：titleId 解析、模块排序、ready.json 形状都对）。

## 管线做了什么

1. `runtime/rewriter/prepare_deps.py`（缺依赖时）+ `pack/rewriter.py c-path` 编出 C 改写器
2. `graphics/widen/scan/wide_scan.py` 出宽屏候选表（可 `--no-widen` 跳过）
3. exefs 的 `main|sdk|subsdk[0-9]` 逐模块改写：`S2A_TARGET=ohos`、`S2A_REWRITE_SPIN=1`
   - 改写器 ohos 分支（rewriter.c 6174-6177）：musl 线程槽走「TP + 探测的签名 TSDOFF 取 pthread key 表 − 8」、
     跳转表 stride 7、fixups 头写 `# TARGET ohos` / `# REWRITE_ABI ohos-sp-safe-v1`、多写 `KEY_TSDOFF_IDX`、不加 LOAD_BIAS
   - rc=3（有缺口、产物照出）按上游口径降级继续，最后打【黄】列模块
4. `ohos/build_signed_modules.py --input <work> --output <carriers> --modules ...` 出 `libs2a_guest_<build_id>.so`
5. 组包根：`ready.json` / `s2arm-import.json` / `game/`（romfs 平铺 + icon.jpg）/ `ohos/`（载体）
6. `package.py` 出未压缩 tar（可选分卷），自带契约自检

手机端：游戏库 → 导入游戏 → 选中 tar（分卷一次选全）→ 解到 `files/games/<key>`。

## 如实说

- **这条线从未在真机上验过**：`build_signed_modules.py` 的 manifest 里 `deviceExecutionVerified` 恒为 `False`；
  上游 README 也把「真机画面/帧率」列为未验。首次导入后启动若报模块错误，先看 `states/<titleId>/debug-env.txt` 与 hilog。
- 只做最小闭环：上游 `pack/stage_rewrite.sh` 里的社区补丁（cpatch）、`nroexe`/`ro LoadNro` 映射、
  fps 表（`S2A_FPS_TSV`）、`addr_need` 播种、宽屏启用表等高级环节**没有搬进来**；
  需要某款游戏用到这些时，按 `stage_rewrite.sh` 的口径逐步补。
- 不改动改写器/载体生成器本身：本目录只负责把它们串起来；两者的契约差异一旦出现，以
  `runtime/rewriter` 与 `ohos/build_signed_modules.py` 的报错为准。