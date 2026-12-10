#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
# 门禁间接：android/tests/vk/run.sh 默认按 standalone/*.sh 通配执行，单跑用 --bc-desc-pool。
set -euo pipefail
repo=$(cd "$(dirname "$0")/../../../.." && pwd)
out="$repo/build/vk-bc-desc-pool"
mkdir -p "$out"
: "${S2A_LAVAPIPE_ICD:?lavapipe required}" "${S2A_VK_LAYER_DIR:?validation required}"
[ -f "$repo/build/c883-ndk/vulkan/vulkan_core.h" ] || { echo 'NDK 29 headers missing' >&2; exit 2; }
inc=()
for d in build/c883-ndk android/tests/vkhost graphics/nvn graphics/nvn/replay graphics/nvn/gfx/nvn \
         graphics/nvn/gfx/nvn/include android/native android/native/nvn android/native/direct runtime/include; do
    inc+=(-I "$repo/$d")
done
src=("$repo/android/tests/vk/t_bc_desc_pool.c" "$repo/graphics/nvn/replay/nvn_unimpl.c")
for f in android/native/nvn/backend_vulkan.c android/native/nvn/nvn_pipe_flight.c android/native/nvn/nvn_vk_pipe_once.c \
         android/native/direct/vk_device.c android/native/direct/gs_path.c android/native/capprobe/capprobe_host.c \
         android/native/nvn/nvn_vk_format.c graphics/nvn/gfx/nvn/nvn_fmt_expand.c \
         android/native/nvn/nvn_vk_driver_cache.c runtime/src/s2a_sha256.c; do
    src+=("$repo/$f")
done
wrap=()
for fn in vkCreateDescriptorPool vkDestroyDescriptorPool vkAllocateDescriptorSets vkFreeDescriptorSets vkResetDescriptorPool vkGetDeviceProcAddr vkDestroyImageView; do
    wrap+=(-Wl,--wrap="$fn")
done
bc_src="$repo/android/native/nvn/nvn_vk_bcdec.c"
layout_mode=${1:-}
if [ "$layout_mode" = --upload-layout ]; then wrap+=(-fno-builtin-memcpy -Wl,--wrap=memcpy); fi
build() {
    cc -D_POSIX_C_SOURCE=200809L -std=c11 -O1 -g -Wall -Wextra -Werror -Wno-unused-parameter \
        -ffunction-sections -fdata-sections -DS2A_ANDROID_VK_BACKEND_NVN_VK=1 -DS2A_BCDEC_HOST_TEST \
        -DS2A_BCDEC_HOST_BUILD_DIAG \
        "${inc[@]}" "${src[@]}" "$1" "${wrap[@]}" -Wl,--gc-sections -lvulkan -lpthread -lm -o "$2"
}
build "$bc_src" "$out/test"
export VK_DRIVER_FILES="$S2A_LAVAPIPE_ICD" VK_LAYER_PATH="$S2A_VK_LAYER_DIR"
export VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation
unset VK_LAYER_ENABLES
export VK_LAYER_VALIDATE_SYNC=1
export S2A_VK_BC_DECODE=force
cat > "$out/vk_layer_settings.txt" <<'SETTINGS'
khronos_validation.syncval_shader_accesses_heuristic = true
SETTINGS
export VK_LAYER_SETTINGS_PATH="$out/vk_layer_settings.txt"

if [ "$layout_mode" = --upload-layout ]; then
    for dq in 0 1; do
        unset S2A_TEST_NVK_DQ
        if [ "$dq" = 1 ]; then export S2A_TEST_NVK_DQ=1; fi
        log="$out/upload-layout-dq$dq.log"
        rc=0
        timeout 180 "$out/test" upload-layout > "$log" 2>&1 || rc=$?
        cat "$log"
        if [ "$rc" != 0 ] || grep -qE 'Validation (Error|Warning)|VUID-|SYNC-HAZARD-|descriptor pool destroyed with' "$log"; then exit 1; fi
    done
    echo "PASS BC upload layouts DQ0/1, VVL+SyncVal=0"
    python3 - "${src[2]}" "$out" <<'PYMUT'
from pathlib import Path
import sys
source = Path(sys.argv[1]).read_text()
out = Path(sys.argv[2])
for name, anchor, replacement in (
    ("shadow-rows", "if (!(whole_mip && packed_row == sh_rp))", "if (1 || !(whole_mip && packed_row == sh_rp))"),
    ("pack-rows", "if (!verify_opaque && row_bytes == packed_row) memcpy(ss.cpu, plane, (size_t)bytes);",
     "if (0 && !verify_opaque && row_bytes == packed_row) memcpy(ss.cpu, plane, (size_t)bytes);"),
    ("strided-packed", "if (!verify_opaque && row_bytes == packed_row) memcpy(ss.cpu, plane, (size_t)bytes);",
     "if (!verify_opaque) memcpy(ss.cpu, plane, (size_t)bytes);"),
    ("partial-coalesced", "if (!(whole_mip && packed_row == sh_rp))",
     "if (!((whole_mip || off.y != 0) && packed_row == sh_rp))"),
):
    if source.count(anchor) != 1:
        raise SystemExit(f"{name}: BC upload mutation anchor changed")
    (out / f"{name}.c").write_text(source.replace(anchor, replacement))
PYMUT
    unset S2A_TEST_NVK_DQ
    for mut in shadow-rows pack-rows partial-coalesced strided-packed; do
        case "$mut" in
            shadow-rows) expected='BC shadow region count for tight' ;;
            pack-rows) expected='BC pack copy count for tight' ;;
            partial-coalesced) expected='BC shadow region count for partial-full-width' ;;
            strided-packed) expected='BC upload byte-exact readback for strided' ;;
        esac
        src[2]="$out/$mut.c"
        build "$bc_src" "$out/$mut"
        log="$out/$mut.log"
        rc=0
        timeout 180 "$out/$mut" upload-layout > "$log" 2>&1 || rc=$?
        if [ "$rc" != 1 ] || ! grep -Fq "$expected" "$log" ||
            grep -qE 'Validation (Error|Warning)|VUID-|SYNC-HAZARD-' "$log"; then
            cat "$log"
            exit 1
        fi
        if [ "$mut" != strided-packed ] && grep -qF 'byte-exact readback' "$log"; then
            cat "$log"
            exit 1
        fi
        echo '【负对照开始】'
        grep -F "$expected" "$log"
        echo '【负对照结束】'
        printf 'BC upload mutation %s caught\n' "$mut"
    done
    exit 0
fi

failed=0
for mode in fragmented out-of-pool fresh-failure destroy-borrowed; do
    log="$out/$mode.log"
    rc=0
    timeout 180 "$out/test" "$mode" > "$log" 2>&1 || rc=$?
    errors=$(grep -cE 'Validation (Error|Warning)|VUID-|SYNC-HAZARD-' "$log" || true)
    if [ "$mode" = destroy-borrowed ]; then
        expected='【红】bcdec: descriptor pool destroyed with 2 borrowed sets'
        if [ "$(grep -Fxc "$expected" "$log")" != 1 ]; then
            echo 'BC borrowed destroy must report exactly two sets' >&2
            rc=1
        fi
        echo '【负对照开始】'
        grep -Fx "$expected" "$log" || true
        echo '【负对照结束】'
    fi
    sed '/^【红】bcdec: descriptor pool destroyed with 2 borrowed sets$/d' "$log"
    if [ "$mode" != destroy-borrowed ] && grep -q 'descriptor pool destroyed with' "$log"; then rc=1; fi
    printf 'bc-desc-pool mode=%s rc=%s VVL+SyncVal=%s\n' "$mode" "$rc" "$errors"
    [ "$rc" = 0 ] && [ "$errors" = 0 ] || failed=1
done
[ "$failed" = 0 ] || exit 1

failed=0
for dq in 0 1; do
    unset S2A_TEST_NVK_DQ S2A_TEST_BC_DETAIL
    if [ "$dq" = 1 ]; then export S2A_TEST_NVK_DQ=1 S2A_TEST_BC_DETAIL=1; fi
    log="$out/dq$dq.log"
    rc=0
    timeout 180 "$out/test" > "$log" 2>&1 || rc=$?
    cat "$log"
    if grep -q 'descriptor pool destroyed with' "$log"; then rc=1; fi
    if [ "$dq" = 1 ]; then
        grep -qE 'bc_build_detail n=64 input_bind_ms=.* views_ms=.* set_lock_alloc_ms=.* update_ms=' "$log" || rc=1
    elif grep -q 'bc_build_detail' "$log"; then rc=1
    fi
    errors=$(grep -cE 'Validation (Error|Warning)|VUID-|SYNC-HAZARD-' "$log" || true)
    printf 'bc-desc-pool dq=%s rc=%s VVL+SyncVal=%s\n' "$dq" "$rc" "$errors"
    if [ "$rc" != 0 ] || [ "$errors" != 0 ] || ! grep -q '^device: llvmpipe' "$log"; then
        failed=1
    fi
done
[ "$failed" = 0 ] || exit 1

# Mutate only copies of the decoder, with the same real driver and validation settings.
python3 - "$bc_src" "$out" <<'PY'
from pathlib import Path
import sys

src = Path(sys.argv[1]).read_text()
out = Path(sys.argv[2])
for name, anchor, replacement in [
    ("one-set", "BC_REC_BATCH = 32", "BC_REC_BATCH = 1"),
    ("no-return", "if (!block) return;", "if (!block || rec->ds) return;"),
    ("no-retry", "block->alloc_failed = 1;", "pthread_mutex_unlock(&bc_rec_pool_mu); return -1;"),
    ("no-decrement", "if (--block->used == 0) block->alloc_failed = 0;",
     "if (block->used == 0) block->alloc_failed = 0;"),
    ("no-destroy-log", "if (block->used)\n            fprintf", "if (0)\n            fprintf"),
]:
    if src.count(anchor) != 1:
        raise SystemExit(f"{name}: mutation anchor changed")
    (out / f"{name}.c").write_text(src.replace(anchor, replacement))
PY

unset S2A_TEST_BC_DETAIL
for mut in one-set no-return no-retry no-decrement no-destroy-log; do
    build "$out/$mut.c" "$out/$mut"
    log="$out/$mut.log"
    rc=0
    args=()
    case "$mut" in
        one-set) expected='BC cold set batching' ;;
        no-return) expected='BC refill must reuse retired sets' ;;
        no-retry) args=(fragmented); expected='BC exhausted existing block must fall back' ;;
        no-decrement) args=(out-of-pool); expected='descriptor pool destroyed with' ;;
        no-destroy-log) args=(destroy-borrowed); expected='【红】bcdec: descriptor pool destroyed with 2 borrowed sets' ;;
    esac
    timeout 180 "$out/$mut" "${args[@]}" > "$log" 2>&1 || rc=$?
    if [ "$mut" = no-destroy-log ]; then
        if [ "$rc" != 0 ] || grep -Fxq "$expected" "$log"; then
            cat "$log"
            echo "【红】BC descriptor pool mutation $mut missed its expected assertion" >&2
            exit 1
        fi
        echo '【负对照开始】'
        echo 'BC borrowed destroy must report exactly two sets'
    else
        expected_rc=1
        if [ "$mut" = no-decrement ]; then expected_rc=0; fi
        if [ "$rc" != "$expected_rc" ] || ! grep -Fq "$expected" "$log"; then
            cat "$log"
            echo "【红】BC descriptor pool mutation $mut missed its expected assertion" >&2
            exit 1
        fi
        echo '【负对照开始】'
        grep -F "$expected" "$log"
        grep -E '^bc-desc-pool (cold alloc_calls|retired views|fault=)' "$log" || true
    fi
    echo '【负对照结束】'
    printf 'bc-desc-pool mutation %s caught\n' "$mut"
done
