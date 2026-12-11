#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# CI 专用精简版 S2Arm ohos/tools/emu/setup.sh：只装 SDK 组件 + 固定版 hvigor，不装模拟器镜像、不需要 qemu。
# 产物目录结构与 setup.sh 相同，供 ohos/tools/build_shell.py --public-sdk 直接使用。
# 缺什么就停在哪一步，报清原因；不做兜底、不猜。
#
# 布局备注（2026-12-11 真实 CI 验证）：
#   windows_linux 包（Linux runner 用）内层是 ohos-sdk/{linux,windows,ohos}/*.zip——
#   我们只取 linux/ 那套（OpenHarmony 变体）；ohos/ 是 HarmonyOS 变体，windows/ 用不上。
#   MAC 包（macos-14 用）内层是 sdk/packages/ohos-sdk/darwin/*.zip。两种布局都认。
set -euo pipefail

die() { printf '[ci-setup] %s\n' "$*" >&2; exit 1; }
log() { printf '[ci-setup] %s\n' "$*"; }
need() { command -v "$1" >/dev/null 2>&1 || die "缺 $1；$2"; }
sha256_of() {
  if command -v sha256sum >/dev/null 2>&1; then sha256sum "$1" | awk '{print $1}'
  elif command -v shasum >/dev/null 2>&1; then shasum -a 256 "$1" | awk '{print $1}'
  else die '缺 sha256sum 或 shasum，无法校验下载'
  fi
}

: "${OHOS_EMU_HOME:=$HOME/.cache/s2arm-ohos-emu}"
: "${OHOS_SDK_API:=26.0.0}"
: "${HVIGOR_VERSION:=6.26.20}"
: "${HVIGOR_REGISTRY:=https://repo.harmonyos.com/npm/}"
# 两个包的 SHA256 都来自镜像同目录的 .sha256 文件（2026-12-11 取）；MAC 包与上游 common.sh 的 pin 逐字一致。
: "${SDK_URL_LINUX:=https://repo.huaweicloud.com/openharmony/os/7.0-Release/ohos-sdk-windows_linux-public.tar.gz}"
: "${SDK_SHA_LINUX:=130a438cbcddd46a2a5b09ee9925339cddf4cca99223329b860f96a5c72f338f}"
: "${SDK_URL_MAC:=https://repo.huaweicloud.com/openharmony/os/7.0-Release/L2-SDK-MAC-M1-PUBLIC.tar.gz}"
: "${SDK_SHA_MAC:=df46e398b391d3406d1eb05e7322c5874f6bf6821e93b1211b36cfcf7a0bbf6f}"

case "$(uname -s):$(uname -m)" in
  Linux:x86_64) URL=$SDK_URL_LINUX; SHA=$SDK_SHA_LINUX; WANT_OS_DIR=linux ;;
  Darwin:arm64) URL=$SDK_URL_MAC;   SHA=$SDK_SHA_MAC;   WANT_OS_DIR=darwin ;;
  *) die "不支持的运行机 $(uname -s) $(uname -m)：workflow 里把 runs-on 换成 ubuntu-latest 或 macos-14" ;;
esac

need curl '安装 curl'
need tar '安装 tar'
need unzip '安装 unzip（workflow 已 apt 安装）'
need node 'PATH 上要有 Node（actions/setup-node）'
need java 'PATH 上要有 Java（actions/setup-java，JDK 17+）'
[ -n "${JAVA_HOME:-}" ] && [ -d "$JAVA_HOME/bin" ] || die '需要 JAVA_HOME 指向 JDK 17+（setup-java 会设）'

SDK_DIR="$OHOS_EMU_HOME/sdk/$OHOS_SDK_API"
HVIGOR_DIR="$OHOS_EMU_HOME/hvigor"
mkdir -p "$OHOS_EMU_HOME/dl" "$SDK_DIR" "$HVIGOR_DIR"

# ---- 1. SDK 包（带 SHA 校验，可被 actions/cache 缓存跳过下载）----
archive="$OHOS_EMU_HOME/dl/$(basename "$URL")"
if [ -f "$archive" ] && [ "$(sha256_of "$archive")" = "$SHA" ]; then
  log "SDK 包缓存命中：$archive"
else
  log "下载 $URL"
  rm -f "$archive.partial"
  curl -fL --connect-timeout 30 --speed-limit 1024 --speed-time 120 \
       --retry 3 --retry-all-errors -o "$archive.partial" "$URL" \
    || die '下载失败：重跑本 job；镜像在国内，海外 runner 偶发超时属正常'
  [ "$(sha256_of "$archive.partial")" = "$SHA" ] \
    || die 'SHA256 不匹配：镜像上的包变了，先人工核对 .sha256 文件再更新本脚本的 pin'
  mv "$archive.partial" "$archive"
fi

# ---- 2. 解出 5 个组件（ets js native previewer toolchains），缺哪个补哪个 ----
missing=()
for c in ets js native previewer toolchains; do
  [ -f "$SDK_DIR/$c/oh-uni-package.json" ] || missing+=("$c")
done
if [ "${#missing[@]}" -gt 0 ]; then
  log "从 SDK 包提取组件：${missing[*]}"
  list="$OHOS_EMU_HOME/dl/$(basename "$URL").list.txt"
  tar -tzf "$archive" > "$list"
  # 组件目录名取倒数第二段：同时兼容 ohos-sdk/<os>/*.zip 与 sdk/packages/ohos-sdk/<os>/*.zip。
  # 注意不要在 awk 正则字符类里写裸 /（mawk/busybox awk 直接报错），用 split 取段。
  os_dir=$(awk -v want="$WANT_OS_DIR" '
    {
      n = split($0, p, "/")
      if (n >= 3 && p[n-2] == "ohos-sdk" && p[n] ~ /\.zip$/) d[p[n-1]] = 1
    }
    END { if (want in d) print want; else for (k in d) print k }' "$list" | head -1)
  [ -n "$os_dir" ] || { head -20 "$list" >&2; die 'SDK 包里既没有 ohos-sdk/<os>/*.zip 也没有 sdk/packages/ohos-sdk/<os>/*.zip 结构；把上面前 20 行贴出来人工核对'; }
  log "组件目录：$os_dir"
  tmp=$(mktemp -d "${OHOS_EMU_HOME}/sdk-unpack.XXXXXX")
  trap 'rm -rf "$tmp"' EXIT
  picks=()
  for c in "${missing[@]}"; do
    mapfile -t zips < <(grep -E "^(sdk/packages/)?ohos-sdk/$os_dir/$c-[^/]+\.zip$" "$list" || true)
    [ "${#zips[@]}" -gt 0 ] || die "清单里没有组件 $c 的 zip（目录 $os_dir）"
    picks+=("${zips[@]}")
  done
  tar -xzf "$archive" -C "$tmp" "${picks[@]}"
  for z in "$tmp"/ohos-sdk/"$os_dir"/*.zip "$tmp"/sdk/packages/ohos-sdk/"$os_dir"/*.zip; do
    [ -f "$z" ] || continue
    unzip -oq "$z" -d "$SDK_DIR"
  done
fi
# 组件 zip 若解出带版本号的目录名（如 ets-26.0.0.38-Beta），归位成规范名
for c in ets js native previewer toolchains; do
  [ -f "$SDK_DIR/$c/oh-uni-package.json" ] && continue
  cand=$(find "$SDK_DIR" -maxdepth 1 -type d -name "$c-*" | head -1)
  if [ -n "$cand" ] && [ -f "$cand/oh-uni-package.json" ]; then
    mv "$cand" "$SDK_DIR/$c"
    log "组件 $c 从版本号目录归位：$(basename "$cand") -> $c"
  fi
done
for c in ets js native previewer toolchains; do
  [ -f "$SDK_DIR/$c/oh-uni-package.json" ] || die "缺组件 $c/oh-uni-package.json：解包不完整，删缓存后重跑"
done

# ---- 3. SDK 自带 ninja 是 x86_64 的，在 arm64 mac 上跑不动就换成宿主 ninja（同 setup.sh）----
sdk_ninja="$SDK_DIR/native/build-tools/cmake/bin/ninja"
if [ ! -x "$sdk_ninja" ] || ! "$sdk_ninja" --version >/dev/null 2>&1; then
  need ninja 'apt-get install ninja-build / brew install ninja'
  [ -e "$sdk_ninja" ] && mv "$sdk_ninja" "$sdk_ninja.bundled"
  ln -sf "$(command -v ninja)" "$sdk_ninja"
  log "已把 SDK 自带 ninja 换成宿主 ninja"
fi

# ---- 4. 固定版 hvigor（缓存命中且版本一致就跳过）----
package="$HVIGOR_DIR/node_modules/@ohos/hvigor/package.json"
version=''
[ -f "$package" ] && version=$(node -p 'require(process.argv[1]).version' "$package")
if [ "$version" != "$HVIGOR_VERSION" ]; then
  (
    cd "$HVIGOR_DIR"
    [ -f package.json ] || npm init -y >/dev/null
    npm install --no-audit --no-fund --registry "$HVIGOR_REGISTRY" \
      "@ohos/hvigor@$HVIGOR_VERSION" "@ohos/hvigor-ohos-plugin@$HVIGOR_VERSION" \
      || die 'hvigor 安装失败：看 npm 输出；国内 registry 对海外 runner 偶发超时，重跑本 job'
  )
fi
version=$(node -p 'require(process.argv[1]).version' "$package")
[ "$version" = "$HVIGOR_VERSION" ] || die "hvigor 版本不对：期望 $HVIGOR_VERSION，装上了 $version"

log "SDK:     $SDK_DIR"
log "hvigor:  $HVIGOR_VERSION"
log '下一步: python3 ohos/tools/build_shell.py --public-sdk --out <新的空目录>'
