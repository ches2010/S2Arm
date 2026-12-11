#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# CI 引擎闭合：公开源码 codecs → ohos/native → ohos/audio → .NET10 NativeAOT → link_engine.py → libS2AEngine.so
# 上游明确把「全量 NativeAOT + 最终链接」标为未验——这一步红是常态，报错直接读日志修，
# 不插 ABI 桩、不静默降级（同 ohos/link_engine.py 的口径）。
set -euo pipefail

die() { printf '[ci-engine] %s\n' "$*" >&2; exit 1; }
step() { printf '\n== %s\n' "$*"; }

REPO=${GITHUB_WORKSPACE:-$(pwd)}
: "${OHOS_EMU_HOME:=$HOME/.cache/s2arm-ohos-emu}"
NATIVE_SDK="$OHOS_EMU_HOME/sdk/26.0.0/native"
[ -f "$NATIVE_SDK/oh-uni-package.json" ] || die '缺 native SDK；先跑 .github/scripts/ci-setup-ohos-sdk.sh'
TOOLCHAIN="$NATIVE_SDK/build/cmake/ohos.toolchain.cmake"
[ -f "$TOOLCHAIN" ] || die "缺工具链文件 $TOOLCHAIN"
[ -f "$REPO/ohos/codecs/build.py" ] || die '仓库里没有 ohos/codecs/build.py（fork 与上游不同步？）'
cd "$REPO"

CODECS_DEPS="$HOME/ohos-codecs/deps"
CODECS_OUT="$HOME/ohos-codecs/out"
OUT="$HOME/ohos-engine-out"
rm -rf "$OUT"; mkdir -p "$OUT" "$CODECS_DEPS" "$CODECS_OUT"
JOBS=$(nproc); [ "$JOBS" -le 8 ] || JOBS=8

step '1/5 公开源码编解码（opus 1.6.1 / libvpx 1.17.0，仓库工具 ohos/codecs/build.py）'
python3 ohos/codecs/build.py --build --native-sdk "$NATIVE_SDK" \
  --bash /bin/bash --make /usr/bin/make \
  --deps "$CODECS_DEPS" --out "$CODECS_OUT" --jobs "$JOBS" \
  | tee "$OUT/codecs-build.log"
OPUS_A=$(find "$CODECS_OUT" -name 'libs2a_opus.a' -print -quit)
VPX_A=$(find "$CODECS_OUT" -name 'libs2a_vpx.a' -print -quit)
[ -n "$OPUS_A" ] || die 'codecs 没产出 libs2a_opus.a'
[ -n "$VPX_A" ] || die 'codecs 没产出 libs2a_vpx.a'
printf 'opus  %s（%s B）\nvpx   %s（%s B）\n' "$OPUS_A" "$(stat -c%s "$OPUS_A")" "$VPX_A" "$(stat -c%s "$VPX_A")"

step '2/5 ohos/native（libs2arm_ohos_native.a / libs2arm_ohos_direct.a / 改写器）'
# 运行时改写器钉版依赖（Capstone 5.0.7 / LZ4 4.4.5，PyPI sdist 双 sha256，仓库自带工具）
REWRITER_DEPS="$HOME/ohos-rewriter-deps"
if [ ! -d "$REWRITER_DEPS/capstone-5.0.7/src" ] || [ ! -d "$REWRITER_DEPS/lz4-4.4.5" ]; then
  python3 runtime/rewriter/prepare_deps.py "$REWRITER_DEPS"
fi
cmake -S ohos/native -B "$OUT/native" -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE="$TOOLCHAIN" -DOHOS_ARCH=arm64-v8a -DCMAKE_BUILD_TYPE=Release \
  -DS2A_REWRITER_DEPS="$REWRITER_DEPS" >/dev/null
cmake --build "$OUT/native" --parallel "$JOBS"
NATIVE_A=$(find "$OUT/native" -name 'libs2arm_ohos_native.a' -print -quit)
DIRECT_A=$(find "$OUT/native" -name 'libs2arm_ohos_direct.a' -print -quit)
REWRITER_A=$(find "$OUT/native" -name 'libs2a_rewriter.a' -print -quit)
[ -n "$NATIVE_A" ] || die 'ohos/native 没产出 libs2arm_ohos_native.a'
[ -n "$REWRITER_A" ] || die 'ohos/native 没产出 libs2a_rewriter.a（共享源清单含 nro_rewrite.c，静态库必须带改写器）'
printf 'native   %s\ndirect   %s\nrewriter %s（Capstone 对象已折入此归档）\n' \
  "$NATIVE_A" "${DIRECT_A:-（无，不参与本次链接）}" "$REWRITER_A"

step '3/5 ohos/audio（libs2arm_ohaudio.a）'
cmake -S ohos/audio -B "$OUT/audio" -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE="$TOOLCHAIN" -DOHOS_ARCH=arm64-v8a -DCMAKE_BUILD_TYPE=Release >/dev/null
cmake --build "$OUT/audio" --parallel "$JOBS"
AUDIO_A=$(find "$OUT/audio" -name 'libs2arm_ohaudio.a' -print -quit)
[ -n "$AUDIO_A" ] || die 'ohos/audio 没产出 libs2arm_ohaudio.a'

step '4/5 NativeAOT 发布（linux-musl-arm64，.NET10，S2ALinkInputs 由 csproj 写出）'
AOT="$OUT/aot"; LINK_INPUTS="$OUT/aot-link-inputs.txt"
# NativeLib=Shared 会让 SDK 用宿主 clang 自己链 linux-musl-arm64 的 S2A.Ohos.so——glibc 宿主链不了
# musl OHOS 目标，而且这一步不属于我们的构建（真实链接由 link_engine.py 用 OHOS 工具链 + version
# script 完成；上游 README「最终链接未验」正指这里）。改 Static：SDK 只做 ar -crs 归档（宿主 ar 与
# 目标架构无关），ILC 的 --nativelib 语义与产物 S2A.Ohos.o 不变；IlcExportUnmanagedEntrypoints 显式
# 保持 Shared 缺省的 true；SDK 的 strip 关掉（最终 .so 由 link_engine 用 OHOS llvm-strip 出）。
dotnet publish ohos/cs/S2A.Ohos.csproj -r linux-musl-arm64 -c Release \
  -o "$AOT" -p:S2ALinkInputs="$LINK_INPUTS" --nologo \
  -p:NativeLib=Static -p:IlcExportUnmanagedEntrypoints=true -p:StripSymbols=false \
  || die 'dotnet publish 失败：读上面第一个 error（上游同样把全量 NativeAOT 标为未验）'
AOT_OBJ=$(find "$AOT" "$REPO/ohos/cs/obj" -path '*linux-musl-arm64/native/S2A.Ohos.o' -print -quit 2>/dev/null || true)
if [ -z "$AOT_OBJ" ]; then
  printf 'publish 目录与 obj 里的 .o：\n' >&2
  find "$AOT" "$REPO/ohos/cs/obj" -name '*.o' -exec basename {} \; 2>/dev/null >&2 || true
  die '找不到 S2A.Ohos.o'
fi
if [ ! -s "$LINK_INPUTS" ]; then
  # csproj 的 S2ALinkInputs 目标没触发（版本差异）时兜底：收集 publish 目录里的运行库 .a
  printf '[ci-engine] S2ALinkInputs 未产出，兜底收集 publish 目录 .a\n' >&2
  find "$AOT" -name '*.a' -not -name 'libS2A.Ohos.a' | sort > "$LINK_INPUTS"
fi
LINES=$(grep -c . "$LINK_INPUTS" || true)
[ "${LINES:-0}" -ge 3 ] || die "aot-link-inputs 只有 $LINES 行，publish 可能没带运行库：$LINK_INPUTS"
printf 'AOT 对象 %s（%s B）；链接输入 %s 行\n' "$AOT_OBJ" "$(stat -c%s "$AOT_OBJ")" "$LINES"

step '5/5 link_engine.py（--no-undefined，无桩真链接）'
LINK_ARGS=(--ndk "$NATIVE_SDK" --aot-object "$AOT_OBJ" --aot-link-inputs "$LINK_INPUTS"
  --native "$NATIVE_A" --audio "$AUDIO_A" --opus "$OPUS_A" --vpx "$VPX_A" --out "$OUT/engine")
[ -n "$DIRECT_A" ] && LINK_ARGS+=(--direct "$DIRECT_A")
LINK_ARGS+=(--rewriter "$REWRITER_A")
python3 ohos/link_engine.py "${LINK_ARGS[@]}"

SO="$OUT/engine/libS2AEngine.so"
[ -f "$SO" ] || die 'link_engine.py 退出 0 但没产出 libS2AEngine.so'

step '产物核对'
NM="$NATIVE_SDK/llvm/bin/llvm-nm"
EXPORTS=$("$NM" -D --defined-only "$SO" 2>/dev/null | grep -cE ' [TW] (s2a_|S2A_|DotNetRuntimeDebugHeader)' || true)
UNDEF=$("$NM" -D --undefined-only "$SO" 2>/dev/null | wc -l)
printf '导出 s2a_*/S2A_*：%s 个；未定义：%s 个（--no-undefined 下应全来自系统库）\n' "${EXPORTS:-0}" "$UNDEF"
[ "${EXPORTS:-0}" -gt 0 ] || die '导出符号里没有 s2a_*/S2A_*：version script 或链接顺序不对'

cd "$OUT/engine"
{
  if [ -f libS2AEngine.stripped.so ]; then
    sha256sum libS2AEngine.so libS2AEngine.stripped.so
  else
    sha256sum libS2AEngine.so
  fi
} | tee SHA256SUMS.txt
printf '\n完成：libS2AEngine.so\n下一步：注入 HAP 的 libs/arm64-v8a/ 后自签装真机。\n'
