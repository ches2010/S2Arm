#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# 门禁间接：android/tests/vk/run.sh 默认执行 standalone/*.sh，也可单跑 --bind-dyn-fastpath。
set -euo pipefail
repo=$(cd "$(dirname "$0")/../../../.." && pwd)
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
source_file=${S2A_VK_BACKEND_SRC:-$repo/android/native/nvn/backend_vulkan.c}
inc=()
for dir in build/c883-ndk android/tests/vkhost graphics/nvn graphics/nvn/replay graphics/nvn/gfx/nvn \
    graphics/nvn/gfx/nvn/include graphics/nvn/gfx/tex android/native android/native/nvn android/native/direct runtime/include; do
    inc+=(-I "$repo/$dir")
done
build() {
    cc -D_POSIX_C_SOURCE=200809L -std=c11 -O1 -g -Wall -Wextra -Werror -Wno-unused-parameter \
        -ffunction-sections -fdata-sections -DS2A_ANDROID_VK_BACKEND_NVN_VK=1 \
        "-DS2A_BIND_BACKEND=\"$1\"" "$repo/android/tests/vk/t_bind_dyn_fastpath.c" \
        "$repo/graphics/nvn/replay/nvn_unimpl.c" "$repo/graphics/nvn/gfx/nvn/nvn_fmt_expand.c" \
        "$repo/android/native/nvn/nvn_vk_format.c" \
        "${inc[@]}" -Wl,--wrap=vkAllocateDescriptorSets -Wl,--gc-sections -lvulkan -lpthread -lm -o "$out/test"
}
build "$source_file"
timeout 30 "$out/test"

if [ "${1:-}" != --mutations ]; then exit 0; fi
python3 - "$source_file" "$out" <<'PY'
from pathlib import Path
import sys

source = Path(sys.argv[1]).read_text()
out = Path(sys.argv[2])
start = source.index("static int update_dynamic_offsets(")
end = source.index("static __attribute__((noinline)) int bind_descriptor_groups_write(", start)
for name, old, new, first, last in (
    ("offset", "b->u.b.off & g_dyn_lo_mask", "b->u.b.off & 0u", 0, start),
    ("stage", "if (!p->stage_nent[st])", "if (!p->stage_nent[st] && p->stage_dyn[st])", start, end),
    ("texel", "if (dirty || p->texel_binds >= 0)", "if (dirty)", end, len(source)),
    ("bounds", "di >= p->ndyn[e->set]", "0", 0, start),
):
    region = source[first:last]
    if region.count(old) != 1:
        raise SystemExit(f"{name}: mutation anchor changed")
    (out / f"{name}.c").write_text(source[:first] + region.replace(old, new) + source[last:])
PY
for mutant in offset stage texel bounds; do
    case "$mutant" in
        offset) expected='offset order and low bits' ;;
        stage) expected='missing stage layout is sticky without a dynamic table' ;;
        texel) expected='texel view format check takes the write path' ;;
        bounds) expected='dynamic array or set bounds reject without recording' ;;
    esac
    build "$out/$mutant.c"
    rc=0
    timeout 30 "$out/test" > "$out/$mutant.log" || rc=$?
    if [ "$rc" != 1 ] || ! grep -Fxq "FAIL: $expected" "$out/$mutant.log"; then
        cat "$out/$mutant.log"
        echo "【红】$mutant: missing expected assertion $expected" >&2
        exit 1
    fi
    echo '【负对照开始】'
    printf 'expected failure: %s\n' "$expected"
    echo '【负对照结束】'
    echo "PASS: dynamic BIND mutation $mutant caught"
done
