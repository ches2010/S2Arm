#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
# 图形 LibPack 存储缓冲窗口补偿：出包库顶点段（翻译器重译、带窗口掩码）→ 生产取库合成（按设备对齐 A 固化掩码）→ 生产解析 / 布局 →
#   回放绘制核心（c0 写原始基址、窗口从 B & -A 起）→ 真实 rp_buf → lavapipe + 校验层（含同步校验）→ 回写客体内存，逐字节比对。
# 料：build/libpack-ssbo-window/stages（宿主出料：S2A_DSH_VK_EMIT_DIR=<仓库>/build/libpack-ssbo-window/stages bash graphics/tools/direct/tests/t_dsh_vk.sh，
#   要 dotnet，容器里没有，由 android/tests/vk/run.sh 在宿主先出；缺料不静默跳过，红）。单独跑用 run.sh --libpack-ssbo-window
# 门禁间接：android/tests/vk/run.sh 默认档按 standalone/*.sh 通配逐个跑
# 撤改负控（各自必须红在「guest bytes」断言，且没有校验层错）：
#   --negative-mask-double 固化的掩码按 2A 取（错档）；--negative-mask-half 按 A/2 取；--negative-window 回放把窗口起点挪出一个 A（基址跨窗）；
#   --negative-cs-gate 计算取库把「非对齐」仍当闸（修前口径）：计算档的非对齐基址不再命中库，红在「library hit」。
set -euo pipefail
repo=$(cd "$(dirname "$0")/../../../.." && pwd)
mode=${1:-}
case "$mode" in ''|--negative-mask-double|--negative-mask-half|--negative-window|--negative-cs-gate|--negative-canon-generation|--negative-canon-digest|--negative-canon-epoch|--negative-canon-clip|--negative-canon-remap|--negative-canon-nan|--negative-canon-source|--negative-canon-recipe-failed|--negative-canon-drop|--negative-marker-renew|--negative-marker-continuity) ;; *) exit 64 ;; esac
stages="${S2A_SSBO_WINDOW_STAGES:-$repo/build/libpack-ssbo-window/stages}"
[ -f "${stages}/window_vs.key" ] || { echo "【红】缺宿主出料 ${stages}（见本脚本文件头）" >&2; exit 2; }
out="$repo/build/vk-libpack-ssbo-window"
mkdir -p "$out/shaders"
: "${S2A_LAVAPIPE_ICD:?lavapipe required}" "${S2A_VK_LAYER_DIR:?validation required}"
glslc_bin=${GLSLC:-glslc}
for shader in libpack_window.frag libpack_full.vert libpack_canon_unmatched.frag \
              libpack_canon_attrs.vert libpack_canon_mrt.frag libpack_canon_depth.frag; do
    "$glslc_bin" --target-env=vulkan1.1 "$repo/android/tests/vk/shaders/$shader" -o "$out/shaders/$shader.spv"
done
inc=()
for d in android/tests/vkhost graphics/nvn/third_party/vulkan-headers/include graphics/nvn graphics/nvn/replay graphics/nvn/gfx/nvn graphics/nvn/gfx/tex \
         graphics/nvn/gfx/nvn/include android/native android/native/nvn android/native/direct android/native/gfx_plat runtime/include; do
    inc+=(-I "$repo/$d")
done
src=("$repo/android/tests/vk/t_replay_libpack_ssbo_window.c" "$repo/graphics/nvn/replay/rp_draw.c" "$repo/graphics/nvn/replay/rp_buf.c" "$repo/graphics/nvn/replay/rp_state.c" "$repo/graphics/nvn/replay/nvn_unimpl.c"
     "$repo/android/native/gfx_plat/nvk_shader.c" "$repo/android/native/nvn/nvn_vk_prog_warm.c" "$repo/android/native/direct/libpack_vk.c"
     "$repo/android/native/nvn/backend_vulkan.c" "$repo/android/native/nvn/nvn_pipe_flight.c" "$repo/android/native/nvn/nvn_vk_pipe_once.c"
     "$repo/android/native/direct/vk_device.c" "$repo/android/native/direct/gs_path.c" "$repo/android/native/capprobe/capprobe_host.c"
     "$repo/android/native/nvn/nvn_vk_format.c" "$repo/graphics/nvn/gfx/nvn/nvn_fmt_expand.c" "$repo/android/native/nvn/nvn_vk_bcdec.c"
     "$repo/android/native/nvn/nvn_vk_program_result.c" "$repo/android/native/nvn/nvn_vk_compute_request.c" "$repo/android/native/nvn/nvn_vk_driver_cache.c"
     "$repo/android/native/direct/source_store.c" "$repo/android/native/direct/control.c" "$repo/android/native/direct/input_identity.c" "$repo/android/native/direct/texture_facts.c"
     "$repo/runtime/src/s2a_sha256.c" "$repo/android/native/direct/json.c" "$repo/android/native/direct/jv.c" "$repo/android/native/direct/compile_request.c" "$repo/android/native/direct/compile_worker.c"
     "$repo/android/native/direct/offline_library.c" "$repo/android/native/direct/program_cache.c" "$repo/runtime/src/direct_host.c"
     "$repo/graphics/nvn/gfx/nvn/nvn_tex.c" "$repo/graphics/nvn/gfx/tex/nvn_deswizzle.c")
binary="$out/test"; log="$out/run.log"
if [ -n "$mode" ]; then
    mutant_dir="$out/${mode#--}.src"
    mkdir -p "$mutant_dir"
    python3 - "$repo" "$mutant_dir" "$mode" <<'PY'
import pathlib, sys
repo, out, mode = pathlib.Path(sys.argv[1]), pathlib.Path(sys.argv[2]), sys.argv[3]
if mode == '--negative-canon-generation':
    path, name = repo / 'android/native/gfx_plat/nvk_shader.c', 'nvk_shader_mutant.c'
    before, after = 'cache->committed >= generation', '1'
elif mode == '--negative-canon-digest':
    path, name = repo / 'android/native/gfx_plat/nvk_shader.c', 'nvk_shader_mutant.c'
    before, after = '!memcmp(payload, current.saved_digest, n)', '1'
elif mode == '--negative-canon-epoch':
    path, name = repo / 'android/native/gfx_plat/nvk_shader.c', 'nvk_shader_mutant.c'
    before, after = 'lp_warm_receipt_covers(&cache, epoch, generation)', 'lp_warm_receipt_covers(&cache, cache.epoch, generation)'
elif mode == '--negative-marker-renew':
    path, name = repo / 'android/native/gfx_plat/nvk_shader.c', 'nvk_shader_mutant.c'
    before, after = 'if (!previous) return;', 'if (1) return;'
elif mode == '--negative-marker-continuity':
    path, name = repo / 'android/native/nvn/backend_vulkan.c', 'backend_vulkan_mutant.c'
    before, after = 'continued = nvk_driver_cache_matches(job->dir, job->uuid, previous_size, previous);', 'continued = 1;'
elif mode.startswith('--negative-canon-'):
    path, name = repo / 'android/native/gfx_plat/nvk_gfx_canon_warm.inc', 'nvk_gfx_canon_warm.inc'
    before, after = {
        '--negative-canon-clip': ('desc.clip_neg1 = (uint8_t)dcc;', 'desc.clip_neg1 = 0;'),
        '--negative-canon-remap': ('.zremap = !dcc,', '.zremap = 0,'),
        '--negative-canon-nan': ('desc.color.blend_en = 1;', 'desc.color.blend_en = 0;'),
        '--negative-canon-source': ('if (pairs_fd < 0 && manifest_fd < 0)', 'if (pairs_fd < 0)'),
        '--negative-canon-recipe-failed': ('!atomic_load(&p->recipe_failed)', '1'),
        '--negative-canon-drop': ('if (!p->dcc && canon_drop_unwritten(&hint))', 'if (p->dcc && canon_drop_unwritten(&hint))'),
    }[mode]
    # Quoted includes prefer the translation unit directory. Copy it next to the mutant.
    (out / 'nvk_shader_mutant.c').write_bytes((path.parent / 'nvk_shader.c').read_bytes())
elif mode == '--negative-cs-gate':
    path, name = repo / 'android/native/gfx_plat/nvk_shader.c', 'nvk_shader_mutant.c'
    before = 'rp_S.skey[5], unaligned ? LIBPACK_SSBO_WINDOW : LIBPACK_ALIGNED,'
    after = 'rp_S.skey[5], unaligned ? LIBPACK_OTHER_STATE : LIBPACK_ALIGNED,'
elif mode == '--negative-window':
    path, name = repo / 'graphics/nvn/replay/rp_draw.c', 'rp_draw_mutant.c'
    before = 'if (align_down && cp->min_ssbo_align > 1) { const uint64_t r = a & (uint64_t)(cp->min_ssbo_align - 1); a -= r; l += r; }'
    after = 'if (align_down && cp->min_ssbo_align > 1) { const uint64_t r = a & (uint64_t)(cp->min_ssbo_align - 1); a -= r; l += r; a += cp->min_ssbo_align; l -= cp->min_ssbo_align; }'
else:
    path, name = repo / 'android/native/direct/libpack_vk.c', 'libpack_mutant.c'
    before = 'w[constant + 3] = 0u - alignment;'
    after = 'w[constant + 3] = 0u - (alignment * 2u);' if mode == '--negative-mask-double' else 'w[constant + 3] = 0u - (alignment / 2u);'
s = path.read_text()
assert s.count(before) == 1, 'mutation anchor changed: ' + mode
(out / name).write_text(s.replace(before, after))
PY
    case "$mode" in
        --negative-window) src[1]="$mutant_dir/rp_draw_mutant.c" ;;
        --negative-cs-gate|--negative-canon-*|--negative-marker-renew) src[5]="$mutant_dir/nvk_shader_mutant.c" ;;
        --negative-marker-continuity) src[8]="$mutant_dir/backend_vulkan_mutant.c" ;;
        *) src[7]="$mutant_dir/libpack_mutant.c" ;;
    esac
    binary="$out/test-${mode#--}"; log="$out/${mode#--}.log"
fi
cc -D_POSIX_C_SOURCE=200809L -std=c11 -O1 -g -Wall -Wextra -Werror -Wno-unused-parameter -ffunction-sections -fdata-sections \
    -DS2A_ANDROID_VK_BACKEND_NVN_VK=1 "${inc[@]}" "${src[@]}" -Wl,--gc-sections -Wl,--wrap=nvn_gpu_vk_pipe_cache_status -Wl,--wrap=nvn_gpu_vk_pipe_cache_flush \
    -Wl,--wrap=vkCreateGraphicsPipelines -Wl,--wrap=vkDestroyPipeline -Wl,--wrap=vkCreatePipelineCache \
    -Wl,--wrap=vkGetPipelineCacheData -Wl,--wrap=vkCreateRenderPass -lvulkan -lpthread -lm -o "$binary"
export VK_ICD_FILENAMES="$S2A_LAVAPIPE_ICD" VK_DRIVER_FILES="$S2A_LAVAPIPE_ICD"
export VK_LAYER_PATH="$S2A_VK_LAYER_DIR" VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation
unset VK_LAYER_ENABLES
export VK_LAYER_VALIDATE_SYNC=1
validation_diagnostic='Validation (Error|Warning)|VUID-|SYNC-HAZARD-|UNASSIGNED-'
# 注入夹具能力判定，实际设备仍须报告并启用 geometryShader；探测合同由 Vulkan 主套件验证。
printf '%s\n' '{"source":"probe","gs_occlusion":"supported"}' > "$out/gs-probe-result.json"
export S2A_CAPPROBE_RESULT="$out/gs-probe-result.json"
run_fixture() {
    rc=0
    S2A_TEST_CANON_DCC="$1" S2A_TEST_DRIVER_MARKERS_ONLY="${2:-}" timeout 600 "$binary" "$out/shaders" "$stages" \
        "$repo/graphics/nvn/games/01006F8002326000/pso_manifest.tsv" > "$log" 2>&1 || rc=$?
}
if [ -n "$mode" ]; then
    case "$mode" in
        --negative-canon-remap|--negative-canon-drop) run_fixture 0 ;;
        --negative-marker-*) run_fixture 1 1 ;;
        *) run_fixture 1 ;;
    esac
    # 撤改后必须红在字节断言上（不是编译 / 设备 / 校验层错），而且不能全红：对齐且余数 0 的用例里错掩码仍可能碰巧对，所以只要求有断言红
    if [ "$mode" = --negative-marker-renew ]; then
        pat='FAIL .*: driver marker growth survives a fresh Warm2 process'; what='续签后的跨进程热启'
    elif [ "$mode" = --negative-marker-continuity ]; then
        pat='FAIL .*: driver marker replaced blob followed by a same-session save: Canon rewarms'; what='外部替换使续签失效'
    elif [ "$mode" = --negative-canon-generation ]; then
        pat='FAIL .*: graphics Canon no marker for uncommitted generation'; what='缓存落盘代际'
    elif [ "$mode" = --negative-canon-digest ]; then
        pat='FAIL .*: graphics Canon rejects a changed cache digest'; what='驱动缓存摘要'
    elif [ "$mode" = --negative-cs-gate ]; then
        pat='FAIL .*: cs-A[0-9]+-rem[0-9]+ library hit'; what='library hit'
    elif [ "$mode" = --negative-canon-epoch ]; then
        pat='FAIL .*: graphics Canon rejects a replaced cache generation'; what='图形 Canon 缓存代际'
    elif [ "$mode" = --negative-canon-clip ]; then
        pat='FAIL .*: graphics Canon depth clip control matches'; what='图形 Canon 深度裁剪'
    elif [ "$mode" = --negative-canon-remap ]; then
        pat='FAIL .*: graphics Canon rewrites both VS variants without DCC'; what='图形 Canon 深度映射'
    elif [ "$mode" = --negative-canon-nan ]; then
        pat='FAIL .*: graphics Canon needs a rewritten FS and mask specialization'; what='图形 Canon NaN 防护'
    elif [ "$mode" = --negative-canon-source ]; then
        pat='FAIL .*: graphics Canon R-only input schedules a pair'; what='清单独立入口'
    elif [ "$mode" = --negative-canon-recipe-failed ]; then
        pat='FAIL .*: graphics Canon failed sibling recipe prevents completion marker'; what='同对一条配方失败时禁写标记'
    elif [ "$mode" = --negative-canon-drop ]; then
        pat='FAIL .*: graphics Canon Mali alone warms drop_unwritten mask 0x01'; what='Mali 裁剪变体'
    else
        pat='FAIL .*: A[0-9]+-rem[0-9]+ guest bytes'; what='guest bytes'
    fi
    if [ "$rc" != 1 ] || ! grep -q 'device: llvmpipe' "$log" || ! grep -qE "$pat" "$log" || grep -qE "$validation_diagnostic" "$log"; then cat "$log"; exit 1; fi
    echo "libpack-ssbo-window $mode: PASS（撤改后红在「${what}」：$(grep -cE "$pat" "$log") 档）"
    if [[ "$mode" = --negative-mask-* ]]; then
        gs_count=$(grep -cE 'FAIL .*: gs-vg[0-9]+-A64-rem[0-9]+ guest bytes' "$log")
        echo "libpack-ssbo-window $mode: GS 逐字节负对照 $gs_count 档"
    fi
    exit 0
fi
for dcc in 1 0; do
    if [ "${S2A_TEST_DRIVER_MARKERS_ONLY:-}" != 1 ]; then
        log="$out/run-dcc-$dcc.log"
        run_fixture "$dcc"
        cat "$log"
        if [ "$rc" != 0 ] || ! grep -q 'device: llvmpipe' "$log" ||
            ! grep -q 'libpack SSBO window: failures=0' "$log" || grep -qE "$validation_diagnostic" "$log"; then
            echo "【红】LibPack 回放或 Vulkan 校验失败（DCC=${dcc}）" >&2
            exit 1
        fi
    fi
    log="$out/markers-dcc-$dcc.log"
    run_fixture "$dcc" 1
    cat "$log"
    if [ "$rc" != 0 ] || ! grep -q 'device: llvmpipe' "$log" ||
        ! grep -q 'driver marker fixture: failures=0' "$log" || grep -qE "$validation_diagnostic" "$log"; then
        echo "【红】Canon 续签或 Vulkan 校验失败（DCC=${dcc}）" >&2
        exit 1
    fi
done
echo '【绿】Canon 驱动缓存续签：两档 DCC 的 Warm2/Warm3 都命中回执，五种无效缓存都重跑，VVL + SyncVal 0 错 0 告警'
if [ "${S2A_TEST_DRIVER_MARKERS_ONLY:-}" = 1 ]; then exit 0; fi
echo '【绿】LibPack 存储缓冲窗口：VS、FS、GS、CS 各 12 档，逐字节读回与手算一致，GS 覆盖点、线、三角，CS 覆盖原子加及旧值，旧库只支持对齐绑定，VVL + SyncVal 0 错 0 告警'
echo '【负对照开始】'
for mutant in mask-double mask-half window cs-gate canon-generation canon-digest canon-epoch canon-clip canon-remap canon-nan canon-source canon-recipe-failed canon-drop marker-renew marker-continuity; do
    if ! bash "$0" "--negative-$mutant"; then
        echo '【负对照结束】'
        echo "【红】LibPack 存储缓冲窗口负对照失败：$mutant" >&2
        exit 1
    fi
done
echo '【负对照结束】'
