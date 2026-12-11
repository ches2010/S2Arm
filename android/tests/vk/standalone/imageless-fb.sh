#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
# 门禁间接：android/tests/vk/run.sh 的 standalone/*.sh 默认档。
set -euo pipefail
repo=$(cd "$(dirname "$0")/../../../.." && pwd)
out="$repo/build/vk-imageless-fb"
mkdir -p "$out"
: "${S2A_LAVAPIPE_ICD:?lavapipe required}" "${S2A_VK_LAYER_DIR:?validation required}"
test -f "$repo/build/c883-ndk/vulkan/vulkan_core.h"
inc=(-I "$repo/build/c883-ndk")
for d in android/tests/vkhost graphics/nvn graphics/nvn/replay graphics/nvn/gfx/nvn \
         graphics/nvn/gfx/nvn/include android/native android/native/nvn android/native/direct runtime/include; do
    inc+=(-I "$repo/$d")
done
src=("$repo/android/tests/vk/t_imageless_fb.c")
for f in android/native/nvn/nvn_pipe_flight.c android/native/nvn/nvn_vk_pipe_once.c \
         android/native/direct/vk_device.c android/native/direct/gs_path.c android/native/capprobe/capprobe_host.c \
         android/native/nvn/nvn_vk_format.c graphics/nvn/gfx/nvn/nvn_fmt_expand.c android/native/nvn/nvn_vk_bcdec.c \
         android/native/nvn/nvn_vk_driver_cache.c runtime/src/s2a_sha256.c graphics/nvn/replay/nvn_unimpl.c; do
    src+=("$repo/$f")
done
build() {   # build <输出> <backend_vulkan.c 路径>
    local bin=$1 backend=$2
    printf '#include "%s"\n' "$backend" > "$bin.c"
    cat >> "$bin.c" <<'C'
int fixture_pending_fb(nvn_gpu_cmd cmd) {
    if (!cmd->pending_pass.renderPass) return 0;
    if (cmd->pending_fb_count && !cmd->pending_fb_views[0]) return -1;
    return 1;
}
unsigned fixture_pass_reopens(nvn_gpu_cmd cmd) { return cmd->area_cuts; }
void fixture_forget_image_metadata(nvn_gpu_tex tex) { tex->fb_image_known = 0; }
int fixture_wsi_targets(nvn_gpu_tex first, nvn_gpu_tex second) {
    struct nvn_gpu_surface_s s = {
        .nimages = 2, .held = -1, .format = first->format, .extent = {first->w, first->h},
    };
    s.images = calloc(s.nimages, sizeof *s.images);
    if (!s.images) return 0;
    s.images[0] = first->image;
    s.images[1] = second->image;
    nvn_gpu_err err = {0};
    const int ok = nvn_gpu_ok(wsi_prepare_present_target(&s, 0, PRESENT_ROTATE, &err)) &&
                   nvn_gpu_ok(wsi_prepare_present_target(&s, 1, PRESENT_ROTATE, &err)) &&
                   nvn_gpu_ok(wsi_prepare_present_target(&s, 0, PRESENT_ROTATE, &err)) &&
                   s.present_targets[0].fb != s.present_targets[1].fb;
    wsi_destroy_swapchain(&s);
    return ok;
}
C
    cc -D_DEFAULT_SOURCE -D_POSIX_C_SOURCE=200809L -std=c11 -O1 -Wall -Wextra -Werror -Wno-unused-parameter \
        -ffunction-sections -fdata-sections -DS2A_ANDROID_VK_BACKEND_NVN_VK=1 "${inc[@]}" "$bin.c" "${src[@]}" \
        -Wl,--gc-sections -Wl,--wrap=vkCreateFramebuffer -Wl,--wrap=vkCmdBeginRenderPass \
        -Wl,--wrap=vkGetDeviceProcAddr -lvulkan -lpthread -lm -o "$bin"
}
build "$out/test" "$repo/android/native/nvn/backend_vulkan.c"
export VK_DRIVER_FILES="$S2A_LAVAPIPE_ICD" VK_LAYER_PATH="$S2A_VK_LAYER_DIR"
export VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation VK_LAYER_VALIDATE_SYNC=1
unset VK_LAYER_ENABLES
diagnostic='Validation (Error|Warning)|VUID-|SYNC-HAZARD-'
for dq in 0 1; do
    if [ "$dq" = 1 ]; then export S2A_TEST_NVK_DQ=1; else unset S2A_TEST_NVK_DQ; fi
    for opt in enabled ordinary; do
        args=()
        if [ "$opt" = ordinary ]; then args+=(--ordinary); fi
        log="$out/dq-$dq-$opt.log"
        timeout 120 "$out/test" "${args[@]}" > "$log" 2>&1 || { cat "$log"; exit 1; }
        if grep -qE "$diagnostic" "$log"; then cat "$log"; exit 1; fi
        grep -E '^FB |^imageless framebuffer fixture' "$log"
        echo "【绿】imageless FB DQ=${dq} ${opt}，VVL + SyncVal 0 错 0 告警"
    done
done

echo '【负对照开始】'
for mutation in image-layers no-pending-attachments; do
    dir="$out/$mutation"
    mkdir -p "$dir"
    python3 - "$repo/android/native/nvn/backend_vulkan.c" "$dir/backend_vulkan.c" "$mutation" <<'PYM'
from pathlib import Path
import sys

src, dst, mutation = sys.argv[1:]
old, new = {
    "image-layers": ("    a->layers = layers ? layers : 1;", "    a->layers = t->layers; (void)layers;"),
    "no-pending-attachments": ("        if (imageless) memcpy(c->pending_fb_views, fb_views, natt * sizeof *fb_views);",
                              "        /* The deferred attachment handles were lost. */"),
}[mutation]
s = Path(src).read_text()
assert s.count(old) == 1, f"{mutation}: anchor changed"
Path(dst).write_text(s.replace(old, new))
PYM
    build "$dir/test" "$dir/backend_vulkan.c"
    rc=0
    S2A_TEST_NVK_DQ=1 timeout 120 "$dir/test" > "$dir/run.log" 2>&1 || rc=$?
    case "$mutation" in
        image-layers) expected='VUID-VkRenderPassBeginInfo-framebuffer-03213' ;;
        no-pending-attachments) expected='FAIL .*deferred begin preserved its own attachment array' ;;
    esac
    if [ "$rc" -ne 1 ] || ! grep -m 1 "$expected" "$dir/run.log"; then cat "$dir/run.log"; exit 1; fi
    echo "【绿】imageless FB $mutation 负控命中"
done
echo '【负对照结束】'
