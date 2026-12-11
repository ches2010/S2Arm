#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
# 门禁间接：android/tests/vk/run.sh 默认按 standalone/*.sh 通配执行，单跑用 --bc1-astc-scratch。
set -euo pipefail
repo=$(cd "$(dirname "$0")/../../../.." && pwd)
out="$repo/build/vk-bc1-astc-scratch"
mkdir -p "$out"
build=$(mktemp -d)
trap 'rm -rf "$build"' EXIT
: "${S2A_LAVAPIPE_ICD:?lavapipe required}" "${S2A_VK_LAYER_DIR:?validation required}"
inc=()
for d in build/c883-ndk android/tests/vkhost graphics/nvn graphics/nvn/replay graphics/nvn/gfx/nvn \
         graphics/nvn/gfx/nvn/include graphics/nvn/gfx/tex android/native android/native/nvn android/native/direct runtime/include; do
    inc+=(-I "$repo/$d")
done
sources=("$repo/android/tests/vk/t_bc1_astc_scratch.c" "$repo/graphics/nvn/replay/nvn_unimpl.c")
for f in android/native/nvn/nvn_pipe_flight.c android/native/nvn/nvn_vk_pipe_once.c \
         android/native/direct/vk_device.c android/native/direct/gs_path.c android/native/capprobe/capprobe_host.c \
         android/native/nvn/nvn_vk_format.c graphics/nvn/gfx/nvn/nvn_fmt_expand.c android/native/nvn/nvn_vk_bcdec.c \
         android/native/nvn/nvn_vk_driver_cache.c runtime/src/s2a_sha256.c graphics/nvn/gfx/nvn/nvn_tex.c \
         graphics/nvn/gfx/tex/nvn_deswizzle.c graphics/nvn/gfx/tex/nvn_bcdec.c; do
    sources+=("$repo/$f")
done
cat > "$build/backend.c" <<'C'
#include "backend_vulkan.c"
int bc1_fixture_open(void) { return bc1_astc_open(); }
void bc1_fixture_drain(void) { vk_dq_drain(); }
int bc1_fixture_encode(nvn_gpu_cmd c, nvn_gpu_tex t, nvn_gpu_buf src, VkExtent3D ext) {
    nvn_gpu_buf_use(c, src);
    return bc1_astc_encode(c, t, src->buffer, 0, (uint64_t)ext.width * ext.height,
                           0, 0, (VkOffset3D){0}, ext);
}
void bc1_fixture_header(nvn_gpu_cmd c, VkDescriptorBufferInfo output, nvn_gpu_buf rb) {
    const VkBufferMemoryBarrier b = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .buffer = output.buffer, .offset = output.offset, .size = 16,
    };
    vkCmdPipelineBarrier(c->cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 1, &b, 0, NULL);
    const VkBufferCopy copy = {.srcOffset = output.offset, .size = 16};
    vkCmdCopyBuffer(c->cb, output.buffer, rb->buffer, 1, &copy);
    nvn_gpu_buf_use(c, rb);
}
int bc1_fixture_mapped(VkBuffer buffer) {
    int mapped = -1;
    pthread_mutex_lock(&g_mu);
    for (nvn_gpu_buf cur = g.bufs; cur; cur = cur->all_next) {
        if (cur->buffer == buffer) {
            mapped = cur->mapped != NULL;
            if (!mapped && (!(cur->memory_flags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) ||
                            (cur->memory_flags & VK_MEMORY_PROPERTY_PROTECTED_BIT))) mapped = -1;
            break;
        }
    }
    pthread_mutex_unlock(&g_mu);
    return mapped;
}
int bc1_fixture_wait_idle(void) {
    struct timespec deadline;
    deadline_after(&deadline, 5000000000ull);
    pthread_mutex_lock(&g_mu);
    while (g.qhead || g.busy) {
        if (pthread_cond_timedwait(&g_cv, &g_mu, &deadline)) break;
    }
    const int done = !g.qhead && !g.busy;
    pthread_mutex_unlock(&g_mu);
    return done;
}
C
compile() {
    cc -D_POSIX_C_SOURCE=200809L -std=c11 -O1 -g -Wall -Wextra -Werror -Wno-unused-parameter \
        -ffunction-sections -fdata-sections -DS2A_ANDROID_VK_BACKEND_NVN_VK=1 -DS2A_BCDEC_HOST_TEST \
        "${inc[@]}" "${sources[@]}" "$build/backend.c" -Wl,--gc-sections \
        -Wl,--wrap=vkGetDeviceProcAddr -Wl,--wrap=vkAllocateMemory -Wl,--wrap=vkMapMemory -lvulkan -lpthread -lm -o "$build/test"
}
export VK_DRIVER_FILES="$S2A_LAVAPIPE_ICD" VK_LAYER_PATH="$S2A_VK_LAYER_DIR"
export VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation VK_LAYER_VALIDATE_SYNC=1
unset VK_LAYER_ENABLES
run() {
    local dq="$1"
    shift
    if [ "$dq" = 0 ]; then
        env -u S2A_TEST_NVK_DQ timeout 180 "$build/test" "$@"
    else
        S2A_TEST_NVK_DQ=1 timeout 180 "$build/test" "$@"
    fi
}
validation='Validation (Error|Warning)|VUID-|SYNC-HAZARD-'
if [ -n "${S2A_BC1_ASTC_SCRATCH_BASELINE:-}" ]; then
    cp "$S2A_BC1_ASTC_SCRATCH_BASELINE"/backend_vulkan{.c,_bc1_astc.inc} "$build/"
    compile
    rc=0
    run 0 --small > "$out/baseline.log" 2>&1 || rc=$?
    cat "$out/baseline.log"
    [ "$rc" = 1 ] && grep -q 'FAIL .*ASTC same-segment reused descriptor' "$out/baseline.log" &&
        ! grep -qE "$validation" "$out/baseline.log"
    exit
fi
compile
for dq in 0 1; do
    for mode in full oom; do
        args=()
        if [ "$mode" = oom ]; then args=(--oom); fi
        log="$out/dq-$dq-$mode.log"
        rc=0
        run "$dq" "${args[@]}" > "$log" 2>&1 || rc=$?
        cat "$log"
        if [ "$rc" != 0 ] || grep -qE "$validation" "$log" ||
           ! grep -qx 'ASTC scratch failures=0' "$log"; then exit 1; fi
        echo "【绿】BC1 ASTC scratch DQ=$dq ${mode}，VVL + SyncVal 0 错 0 告警"
    done
done

cp "$repo/android/native/nvn/backend_vulkan.c" "$build/backend_vulkan.c"
echo '【负对照开始】'
for mutation in no-war no-header-clear; do
    python3 - "$repo/android/native/nvn/backend_vulkan_bc1_astc.inc" "$build/backend_vulkan_bc1_astc.inc" "$mutation" <<'PYM'
from pathlib import Path
import sys

src, dst, mutant = sys.argv[1:]
source = Path(src).read_text()
if mutant == "no-war":
    old = """        vkCmdPipelineBarrier(c->cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             0, 0, NULL, 1, &payload, 0, NULL);"""
    new = "        (void)payload;"
else:
    old = "    vkCmdFillBuffer(c->cb, buffer, 0, 16, 0);"
    new = "    if (!reuse) vkCmdFillBuffer(c->cb, buffer, 0, 16, 0);"
assert source.count(old) == 1, mutant
Path(dst).write_text(source.replace(old, new))
PYM
    compile
    log="$out/$mutation.log"
    rc=0
    run 1 --small > "$log" 2>&1 || rc=$?
    case "$mutation" in
        no-war) expected='ASTC payload WAR edge missing' ;;
        no-header-clear) expected='ASTC header clear removes preceding transparent marker' ;;
    esac
    if [ "$rc" != 1 ] || ! grep -q "FAIL .* $expected" "$log"; then
        cat "$log"
        echo "【红】BC1 ASTC $mutation 未命中 rc=$rc" >&2
        exit 1
    fi
    grep -E 'FAIL |SYNC-HAZARD-' "$log"
    echo "【绿】BC1 ASTC $mutation 负控命中"
done
echo '【负对照结束】'
