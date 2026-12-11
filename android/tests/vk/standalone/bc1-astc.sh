#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
# 门禁间接：android/tests/vk/run.sh 默认按 standalone/*.sh 通配执行。
set -euo pipefail
repo=$(cd "$(dirname "$0")/../../../.." && pwd)
out="$repo/build/vk-bc1-astc"
mkdir -p "$out/negative"
astc="$repo/graphics/third_party/astc-encoder"
"${CXX:-c++}" -std=c++14 -O1 -fPIC -shared -DNDEBUG -DASTCENC_BLOCK_MAX_TEXELS=16 \
    "$astc"/astcenc_*.cpp -o "$out/libastcdecode.so"
: "${S2A_LAVAPIPE_ICD:?lavapipe required}" "${S2A_VK_LAYER_DIR:?validation required}"
[ -f "$repo/build/c883-ndk/vulkan/vulkan_core.h" ] || { echo 'NDK 29 headers missing' >&2; exit 2; }
inc=(-I "$repo/build/c883-ndk" -I "$astc")
for d in android/tests/vkhost graphics/nvn graphics/nvn/replay graphics/nvn/gfx/nvn graphics/nvn/gfx/nvn/include graphics/nvn/gfx/tex android/native android/native/nvn android/native/direct runtime/include; do
    inc+=(-I "$repo/$d")
done
src=("$repo/android/tests/vk/t_bc1_astc.c" "$repo/graphics/nvn/replay/nvn_unimpl.c")
for f in android/native/nvn/nvn_pipe_flight.c android/native/nvn/nvn_vk_pipe_once.c android/native/direct/vk_device.c android/native/direct/gs_path.c android/native/capprobe/capprobe_host.c android/native/nvn/nvn_vk_format.c graphics/nvn/gfx/nvn/nvn_fmt_expand.c android/native/nvn/nvn_vk_bcdec.c android/native/nvn/nvn_vk_driver_cache.c runtime/src/s2a_sha256.c graphics/nvn/gfx/nvn/nvn_tex.c graphics/nvn/gfx/tex/nvn_deswizzle.c graphics/nvn/gfx/tex/nvn_bcdec.c; do
    src+=("$repo/$f")
done
compile_fixture() {
    local dir=$1
    cat > "$dir/backend.c" <<'C'
#include "backend_vulkan.c"
int bc1_fixture_pack(uint8_t *dst, const uint8_t *src, uint64_t packed_row,
                     uint64_t rows, uint64_t stride, int verify_opaque) {
    return bc_pack_slice(dst, src, packed_row, rows, stride, verify_opaque);
}
void bc1_fixture_payload(nvn_gpu_cmd c, nvn_gpu_tex t, nvn_gpu_buf dst) {
    image_barrier(c, t, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    for (uint32_t l = 0; l < t->levels; l++) {
        uint64_t offset, row, plane, total;
        uint32_t layers;
        if (!bc_shadow_layout(t, 16, l, &offset, &row, &plane, &layers, &total)) return;
        const uint32_t w = t->w >> l, h = t->h >> l;
        for (uint32_t y = 0; y < layers; y++) {
            const VkBufferImageCopy copy = {
                .bufferOffset = offset + (uint64_t)y * plane,
                .imageSubresource = {t->aspect, l, y, 1},
                .imageExtent = {w ? w : 1, h ? h : 1, 1},
            };
            vkCmdCopyImageToBuffer(c->cb, t->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst->buffer, 1, &copy);
        }
    }
    image_barrier(c, t, VK_IMAGE_LAYOUT_GENERAL);
    nvn_gpu_buf_use(c, dst);
}
C
    cc -D_POSIX_C_SOURCE=200809L -std=c11 -O1 -g -Wall -Wextra -Werror -Wno-unused-parameter \
        -ffunction-sections -fdata-sections -DS2A_ANDROID_VK_BACKEND_NVN_VK=1 "${inc[@]}" "${src[@]}" "$dir/backend.c" \
        -Wl,--gc-sections -Wl,--wrap=nvn_deswizzle -Wl,--wrap=vkCreateImage -Wl,--wrap=vkCreateImageView \
        -Wl,--wrap=vkGetPhysicalDeviceFormatProperties -Wl,--wrap=vkGetPhysicalDeviceImageFormatProperties \
        -Wl,--wrap=vkAllocateMemory -Wl,--wrap=vkDestroyImage \
        -L"$out" -Wl,-rpath,"$out" -lastcdecode -lvulkan -lpthread -lm -o "$dir/test"
}
compile_fixture "$out"
"${GLSLC:-glslc}" --target-env=vulkan1.1 "$repo/android/tests/vk/shaders/samp_at.comp" -o "$out/samp_at.comp.spv"
export VK_DRIVER_FILES="$S2A_LAVAPIPE_ICD" VK_LAYER_PATH="$S2A_VK_LAYER_DIR" VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation
unset VK_LAYER_ENABLES
export VK_LAYER_VALIDATE_SYNC=1
validation_diagnostic='Validation (Error|Warning)|VUID-|SYNC-HAZARD-'
for dq in 0 1; do
    if [ "$dq" = 1 ]; then export S2A_TEST_NVK_DQ=1; else unset S2A_TEST_NVK_DQ; fi
    log="$out/run-dq$dq.log"
    set +e
    timeout 180 "$out/test" > "$log" 2>&1
    rc=$?
    set -e
    if [ "$rc" -ne 0 ] || grep -qE "$validation_diagnostic" "$log"; then
        cat "$log"
        echo "【红】BC1 ASTC fixture DQ=$dq rc=$rc" >&2
        exit 1
    fi
    grep -E '^BC1 plain snapshot attempt=|^BC1 ASTC shader failures=' "$log"
    echo "【绿】BC1 ASTC / plain 快照 DQ=${dq}，VVL + SyncVal 0 错 0 告警"
    log="$out/cold-dq$dq.log"
    rc=0
    timeout 180 "$out/test" --cold "$out" > "$log" 2>&1 || rc=$?
    if [ "$rc" -ne 0 ] || grep -qE "$validation_diagnostic" "$log"; then
        cat "$log"
        echo "【红】BC1 cold DQ=$dq rc=$rc" >&2
        exit 1
    fi
    grep -E '^BC1 cold (fmt|cases)=' "$log"
    echo "【绿】BC1 cold 正常 / ASTC 拒绝 / 分配 OOM DQ=${dq}，VVL + SyncVal 0 错 0 告警"
done
unset S2A_TEST_NVK_DQ

# 分别吞掉直调透明守卫、强迫已验快照重复分类。
echo '【负对照开始】'
for mutation in no-alpha-guard recheck-verified; do
    dir="$out/negative/$mutation"
    mkdir -p "$dir"
    cp "$repo/android/native/nvn/backend_vulkan.c" "$dir/backend_vulkan.c"
    python3 - "$repo/android/native/nvn/backend_vulkan_bc1_astc.inc" "$dir/backend_vulkan_bc1_astc.inc" "$mutation" <<'PYM'
from pathlib import Path
import sys

src, dst, mutation = sys.argv[1:]
source = Path(src).read_text()
edits = {
    "no-alpha-guard": (
        "            if (!bc1_astc_block_opaque(block[0], block[1])) return 0;\n",
        "",
    ),
    "recheck-verified": (
        "            memcpy(dst + y * packed_row, src + y * row_bytes, (size_t)packed_row);\n        return 1;",
        "            memcpy(dst + y * packed_row, src + y * row_bytes, (size_t)packed_row);",
    ),
}
old, new = edits[mutation]
assert source.count(old) == 1, f"{mutation}: BC1 mutation anchor changed"
Path(dst).write_text(source.replace(old, new))
PYM
    compile_fixture "$dir"
    case "$mutation" in
        no-alpha-guard) expected='BC1 direct pack rejects transparent tail' ;;
        recheck-verified) expected='BC1 checked pack must not classify again' ;;
    esac
    rc=0
    "$dir/test" --pack-only > "$dir/run.log" 2>&1 || rc=$?
    if [ "$rc" -ne 1 ] || ! grep -q "FAIL .* $expected" "$dir/run.log" ||
        ! grep -qx 'BC1 CPU pack failures=1' "$dir/run.log"; then
        cat "$dir/run.log"
        echo "【红】BC1 $mutation 负控未命中 rc=$rc" >&2
        exit 1
    fi
    echo "【绿】BC1 $mutation 负控命中"
done
echo '【负对照结束】'

# 撤掉普通存储的快照复用，回放必须识别同一份层级数据被再次解排。
dir="$out/negative/no-plain-reuse"
mkdir -p "$dir"
cp "$repo/android/native/nvn/backend_vulkan.c" "$dir/backend_vulkan.c"
python3 - "$repo/android/native/nvn/backend_vulkan_bc1_snapshot.inc" "$dir/backend_vulkan_bc1_snapshot.inc" <<'PYM'
from pathlib import Path
import sys

source = Path(sys.argv[1]).read_text()
anchor = "    const int reuse_plain = !opaque && !bc1_astc_image(t);\n"
assert source.count(anchor) == 1, "BC1 plain snapshot mutation anchor changed"
Path(sys.argv[2]).write_text(source.replace(anchor, anchor + "    if (reuse_plain) { free(plan.bytes); return 0; }\n"))
PYM
compile_fixture "$dir"
rc=0
S2A_TEST_NVK_DQ=1 timeout 180 "$dir/test" > "$dir/run.log" 2>&1 || rc=$?
echo '【负对照开始】'
if [ "$rc" -ne 1 ] || ! grep -q 'FAIL .*BC1 plain snapshot decodes each subresource once' "$dir/run.log" ||
   grep -qE "$validation_diagnostic" "$dir/run.log"; then
    cat "$dir/run.log"
    echo "【红】BC1 普通存储快照复用负控未命中 rc=$rc" >&2
    exit 1
fi
grep -E '^BC1 plain snapshot attempt=|FAIL .*BC1 plain snapshot decodes each subresource once' "$dir/run.log"
echo '【负对照结束】'
echo '【绿】BC1 撤掉普通存储快照复用的负控命中'

# 破坏透明块标记，只重新编着色器；像素正控继续通过，整张纹理的回落断言必须红。
python3 - "$repo/android/native/nvn/bc1_astc_shaders/encode.comp" "$out/negative/encode.comp" <<'PY'
from pathlib import Path
import sys
source = Path(sys.argv[1]).read_text()
anchor = "        atomicOr(dst.needs_rgba, 1u);"
assert source.count(anchor) == 1, "BC1 ASTC mutation anchor changed"
Path(sys.argv[2]).write_text(source.replace(anchor, ""))
PY
"${GLSLC:-glslc}" --target-env=vulkan1.1 -O "$out/negative/encode.comp" -o "$out/negative/encode.comp.spv"
set +e
timeout 180 "$out/test" "$out/negative" > "$out/negative.log" 2>&1
rc=$?
set -e
if [ "$rc" -ne 1 ] || ! grep -q 'FAIL .*BC1 transparent block must mark the texture for RGBA8' "$out/negative.log" ||
   ! grep -q 'BC1 ASTC shader failures=1' "$out/negative.log" ||
   grep -qE "$validation_diagnostic" "$out/negative.log"; then
    cat "$out/negative.log"
    echo "【红】BC1 ASTC 透明标记负控未命中 rc=$rc" >&2
    exit 1
fi
echo '【绿】BC1 ASTC 计算编码、透明黑保底、原 BC 回读；撤透明标记负控命中'

# 冷建必须同时守住分配次数、以及最后一级最后一层的透明块。
echo '【负对照开始】'
for mutation in early-placeholder force-opaque; do
    dir="$out/negative/$mutation"
    mkdir -p "$dir"
    cp "$repo/android/native/nvn/backend_vulkan.c" "$dir/backend_vulkan.c"
    python3 - "$repo/android/native/nvn/backend_vulkan_bc1_snapshot.inc" "$dir/backend_vulkan_bc1_snapshot.inc" "$mutation" <<'PYM'
from pathlib import Path
import sys

src, dst, mutation = sys.argv[1:]
source = Path(src).read_text()
if mutation == "early-placeholder":
    anchor = "    if (!bc1_snapshot_prepare(&shape, src, size, serial, &plan)) return 0;"
    edit = """    nvn_gpu_tex placeholder = NULL;
    if (!rc_is(nvn_gpu_tex_create(d, &placeholder, err), NVN_GPU_OK)) return -1;
    nvn_gpu_tex_release(placeholder);
""" + anchor
else:
    anchor = "bc1_snapshot_create_exact(d, plan.opaque, &target, err)"
    edit = "bc1_snapshot_create_exact(d, 1, &target, err)"
assert source.count(anchor) == 1, f"{mutation}: BC1 cold mutation anchor changed"
Path(dst).write_text(source.replace(anchor, edit))
PYM
    compile_fixture "$dir"
    case "$mutation" in
        early-placeholder) expected='BC1 cold one successful backing' ;;
        force-opaque) expected='BC1 cold selects exact alpha format' ;;
    esac
    rc=0
    S2A_TEST_NVK_DQ=1 timeout 180 "$dir/test" --cold "$out" > "$dir/run.log" 2>&1 || rc=$?
    if [ "$rc" -ne 1 ] || ! grep -q "FAIL .* $expected" "$dir/run.log" ||
        grep -qE "$validation_diagnostic" "$dir/run.log"; then
        cat "$dir/run.log"
        echo "【红】BC1 cold $mutation 负控未命中 rc=$rc" >&2
        exit 1
    fi
    grep -m 1 "FAIL .* $expected" "$dir/run.log"
    echo "【绿】BC1 cold $mutation 负控命中"
done
echo '【负对照结束】'
