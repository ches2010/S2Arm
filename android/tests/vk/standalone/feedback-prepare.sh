#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
# 门禁间接：android/tests/vk/run.sh 默认档按 standalone/*.sh 通配逐个跑。
set -euo pipefail
repo=$(cd "$(dirname "$0")/../../../.." && pwd)
out="$repo/build/vk-feedback-prepare"
mkdir -p "$out"
inc=()
for d in android/tests/vkhost build/c883-ndk graphics/nvn graphics/nvn/replay graphics/nvn/gfx/nvn graphics/nvn/gfx/nvn/include android/native android/native/nvn android/native/direct runtime/include; do
    inc+=(-I "$repo/$d")
done
src=("$repo/android/tests/vk/t_feedback_prepare.c" "$repo/graphics/nvn/replay/nvn_unimpl.c")
for f in android/native/nvn/nvn_pipe_flight.c android/native/nvn/nvn_vk_pipe_once.c android/native/direct/vk_device.c android/native/direct/gs_path.c android/native/capprobe/capprobe_host.c android/native/nvn/nvn_vk_format.c graphics/nvn/gfx/nvn/nvn_fmt_expand.c android/native/nvn/nvn_vk_bcdec.c android/native/nvn/nvn_vk_driver_cache.c runtime/src/s2a_sha256.c; do
    src+=("$repo/$f")
done
build() {
    local kind=$1 dir="$out/$1"
    mkdir -p "$dir"
    python3 - "$repo/android/native/nvn" "$dir" "$kind" <<'PYM'
from pathlib import Path
import re
import sys

root, dst = map(Path, sys.argv[1:3])
kind = sys.argv[3]
backend = (root / 'backend_vulkan.c').read_text()
feedback = (root / 'backend_vulkan_feedback.inc').read_text()

def prepend(source, function, statement):
    pattern = rf'(static (?:int|uint16_t|struct feedback_copy \*)\s*{function}\([^{{}}]*\) \{{)'
    source, count = re.subn(pattern, rf'\1\n    {statement}', source)
    assert count == 1, f'{function}: fixture anchor changed'
    return source

backend = prepend(backend, 'feedback_alloc', 'if (probe.fail_alloc) return NULL;')
for function in ('overlap', 'writes', 'add'):
    feedback = prepend(feedback, f'feedback_{function}', f'probe.{function}++;')
# 本夹具只核规划决议。真实拆通道与绘制由 feedback-image / feedback-read 验证。
feedback = prepend(feedback, 'feedback_restart',
                   'probe.restart++; probe.restart_mask = read_mask; return 1;')

if kind != 'positive':
    edits = {
        'color': ('feedback_add_attachment(d->color[i].view, att_imgs, &n_att_imgs, &att_bloom);', '(void)d->color[i].view;'),
        'depth': ('feedback_add_attachment(d->depth.view, att_imgs, &n_att_imgs, &att_bloom);', ''),
        'stencil': ('feedback_add_attachment(d->stencil.view, att_imgs, &n_att_imgs, &att_bloom);', ''),
        'writes': ('if (c->feedback_read_mask & NVK_FB_READ_DS) feedback_writes_once(c, &writes);', ''),
        'rollback': ('feedback_free_list(first);', '(void)first;'),
    }
    old, new = edits[kind]
    assert feedback.count(old) == 1, f'{kind}: mutation anchor changed'
    feedback = feedback.replace(old, new)

(dst / 'backend_vulkan.c').write_text(backend)
(dst / 'backend_vulkan_feedback.inc').write_text(feedback)
PYM
    cc -D_POSIX_C_SOURCE=200809L -std=c11 -O1 -g -Wall -Wextra -Werror -Wno-unused-parameter \
        -ffunction-sections -fdata-sections -DS2A_ANDROID_VK_BACKEND_NVN_VK=1 \
        -I "$dir" "${inc[@]}" "${src[@]}" -Wl,--gc-sections -lvulkan -lpthread -lm -o "$dir/test"
}

if [ "${1:-}" = --baseline ]; then
    build positive
    exec "$out/positive/test"
fi
build positive
"$out/positive/test"
echo '【负对照开始】'
for kind in color depth stencil writes rollback; do
    build "$kind"
    case "$kind" in
        color|depth|stencil) want="$kind Bloom reaches exact overlap" ;;
        writes) want='unsampled depth write exits read-only pass' ;;
        rollback) want='late IMAGE fully rolls back tentative snapshot' ;;
    esac
    log="$out/$kind/run.log"
    rc=0
    "$out/$kind/test" > "$log" 2>&1 || rc=$?
    if [ "$rc" -ne 1 ] || ! grep -Fxq "FAIL $want" "$log"; then
        cat "$log"
        echo "【红】feedback-prepare $kind 负控未命中 rc=$rc" >&2
        exit 1
    fi
    grep -Fx "FAIL $want" "$log"
done
echo '【负对照结束】'
echo '【绿】feedback-prepare 5 项负控均命中'
