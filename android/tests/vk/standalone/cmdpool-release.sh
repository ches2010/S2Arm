#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
# 门禁间接：android/tests/vk/run.sh 默认档按 standalone/*.sh 通配逐个跑。
set -euo pipefail
repo=$(cd "$(dirname "$0")/../../../.." && pwd)
out="$repo/build/vk-cmdpool-release"
mkdir -p "$out/shaders"
: "${S2A_LAVAPIPE_ICD:?lavapipe required}" "${S2A_VK_LAYER_DIR:?validation required}"
[ -f "$repo/build/c883-ndk/vulkan/vulkan_core.h" ] || { echo 'NDK 29 headers missing' >&2; exit 2; }
glslc=${GLSLC:-glslc}
"$glslc" --target-env=vulkan1.1 "$repo/android/native/nvn/blit_shaders/fullscreen.vert" -o "$out/shaders/fullscreen.vert.spv"
"$glslc" --target-env=vulkan1.1 "$repo/android/tests/vk/shaders/solid_green.frag" -o "$out/shaders/solid_green.frag.spv"
inc=()
for d in android/tests/vkhost build/c883-ndk graphics/nvn graphics/nvn/replay graphics/nvn/gfx/nvn graphics/nvn/gfx/nvn/include android/native android/native/nvn android/native/direct runtime/include; do inc+=(-I "$repo/$d"); done
src=("$repo/android/tests/vk/t_cmdpool_release.c" "$repo/graphics/nvn/replay/nvn_unimpl.c")
for f in android/native/nvn/nvn_pipe_flight.c android/native/nvn/nvn_vk_pipe_once.c android/native/direct/vk_device.c android/native/direct/gs_path.c android/native/capprobe/capprobe_host.c android/native/nvn/nvn_vk_format.c graphics/nvn/gfx/nvn/nvn_fmt_expand.c android/native/nvn/nvn_vk_bcdec.c android/native/nvn/nvn_vk_driver_cache.c runtime/src/s2a_sha256.c; do src+=("$repo/$f"); done
wrap=()
for fn in vkAllocateCommandBuffers vkResetCommandPool vkCreateQueryPool vkDestroyQueryPool calloc; do wrap+=(-Wl,--wrap="$fn"); done
build() {
    cc -D_POSIX_C_SOURCE=200809L -std=c11 -O1 -g -Wall -Wextra -Werror -Wno-unused-parameter \
        -ffunction-sections -fdata-sections -DS2A_ANDROID_VK_BACKEND_NVN_VK=1 \
        "${inc[@]}" "${src[@]}" "$2" "${wrap[@]}" -Wl,--gc-sections -lvulkan -lpthread -lm -o "$1"
}

export VK_DRIVER_FILES="$S2A_LAVAPIPE_ICD" VK_LAYER_PATH="$S2A_VK_LAYER_DIR" VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation
unset VK_LAYER_ENABLES
export VK_LAYER_VALIDATE_SYNC=1
cat > "$out/vk_layer_settings.txt" <<'SETTINGS'
khronos_validation.validate_sync = true
khronos_validation.syncval_shader_accesses_heuristic = true
SETTINGS
export VK_LAYER_SETTINGS_PATH="$out/vk_layer_settings.txt"
vk_bad='Validation (Error|Warning)|VUID-|SYNC-HAZARD-'
backend="$repo/android/native/nvn/backend_vulkan.c"
build "$out/test" "$backend"

bad=0
for dq in 0 1; do
    log="$out/dq$dq.log"
    rc=0
    timeout 120 "$out/test" "$out/shaders" "$dq" > "$log" 2>&1 || rc=$?
    cat "$log"
    if [ "$rc" -ne 0 ] || grep -qE "$vk_bad" "$log" || ! grep -qx 'cmdpool-release failures=0' "$log"; then
        bad=1
    fi
done
if [ "${1:-}" = --baseline ]; then exit "$bad"; fi
if [ "$bad" -ne 0 ]; then exit 1; fi
echo '【绿】cmdpool-release DQ=0/1，VVL + SyncVal 0 错 0 告警'

echo '【负对照开始】'
for kind in reset-flags timestamp-cleanup; do
    mut="$out/$kind"
    mkdir -p "$mut"
    python3 - "$backend" "$mut/backend_vulkan.c" "$kind" <<'PYM'
from pathlib import Path
import sys

src, dst, kind = sys.argv[1:]
text = Path(src).read_text()
edits = {
    'reset-flags': (
        'vkResetCommandPool(g.d, entry.pool, flags)',
        '((void)flags, vkResetCommandPool(g.d, entry.pool, 0))',
    ),
    'timestamp-cleanup': (
        '            if (c->tsq) vkDestroyQueryPool(g.d, c->tsq, NULL);  // 遮挡池失败',
        '',
    ),
}
old, new = edits[kind]
assert text.count(old) == 1, f'{kind}: mutation anchor changed'
Path(dst).write_text(text.replace(old, new))
PYM
    build "$mut/test" "$mut/backend_vulkan.c"
    want='driver receives RELEASE_RESOURCES on reuse 32 and 64 only'
    if [ "$kind" = timestamp-cleanup ]; then want='timestamp query pool destroyed exactly once after injected begin OOM'; fi
    for dq in 0 1; do
        log="$mut/dq$dq.log"
        rc=0
        timeout 120 "$mut/test" "$out/shaders" "$dq" > "$log" 2>&1 || rc=$?
        if [ "$rc" -ne 1 ] || grep -qE "$vk_bad" "$log" || ! grep -Fxq "FAIL $want" "$log"; then
            cat "$log"
            echo "【红】cmdpool-release $kind DQ=$dq 未命中预期断言" >&2
            exit 1
        fi
        echo "【绿】cmdpool-release $kind DQ=$dq 命中 $want"
        grep -E '^cmdpool-release dq=|^cmdpool-begin-oom dq=' "$log"
    done
done
echo '【负对照结束】'
