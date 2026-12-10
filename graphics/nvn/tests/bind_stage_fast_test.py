#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""真实 bind_stage_at + 宿主后端替身。入口计数和变异只写临时副本。"""
import argparse
import os
from pathlib import Path
import shlex
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[3]
REPLAY = Path("graphics/nvn/replay")
MODULES = ("rp_exec rp_copy_t2b rp_clear_tex rp_draw_tex rp_state rp_entry rp_res rp_buf "
           "rp_pass rp_present rp_split nvn_unimpl").split()
BUILD_ENTRY = "    const int bpm = gfx ? bind_part_mode() : 0;"
HOOKS = r"""
int test_bind_stage(nvn_gpu_cmd c, const struct rp_prog *pg, int st, uint32_t base_instance,
                    int keep, int part, const nvn_gpu_view *tv, const nvn_gpu_samp *ts) {
    struct rp_rec *const R = rp_rec_cur;
    g_bind_keep[0] = keep;
    g_bind_part_dirty[0] = part;
    return bind_stage_at(R, c, pg, 0, st, base_instance, tv, ts, NULL, NULL);
}
void test_bind_dims(uint32_t x, uint32_t y, uint32_t z) {
    g_disp_dim[0] = x; g_disp_dim[1] = y; g_disp_dim[2] = z;
}
int test_drv0_prefix(void) {
    drv0_key a, b;
    memset(&a, 0xac, sizeof a);
    memset(&b, 0x93, sizeof b);
    memset(&a, 0, offsetof(drv0_key, dim));
    memset(&b, 0, offsetof(drv0_key, dim));
    a.st = b.st = 4;
    a.base_instance = b.base_instance = 1039;
    nvn_gpu_slice in = {.off = 0x314}, out = {0};
    drv0_store(&a, &in);
    return drv0_lookup(&b, &out) && out.off == in.off;
}
"""


def replace(source, old, new):
    if source.count(old) != 1:
        raise SystemExit(f"测试锚点不唯一：{old}")
    return source.replace(old, new)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--tree", type=Path, default=ROOT)
    parser.add_argument("--source", type=Path)
    parser.add_argument("--sanitize", choices=["address,undefined", "memory"])
    parser.add_argument("--no-mutations", action="store_true")
    args = parser.parse_args()
    root = args.tree.resolve()
    source = (args.source or root / REPLAY / "rp_draw.c").read_text()
    cc = shlex.split(os.environ.get("CC", "cc"))
    san = [f"-fsanitize={args.sanitize}", "-fno-sanitize-recover=all"] if args.sanitize else []
    pie = args.sanitize == "memory"
    flags = ["-std=c11", "-O1", "-g", "-D_DEFAULT_SOURCE", "-Wall", "-Wextra", "-Werror",
             "-I.", "-Igraphics/nvn/gfx/nvn", "-Igraphics/nvn/gfx/nvn/include",
             "-Igraphics/nvn/gfx/tex", "-Igraphics/nvn/tests", f"-I{REPLAY}", *san]
    if pie:
        flags += ["-fPIE"]
    weak = subprocess.check_output([sys.executable, "tools/weak_link_decl.py", "flags", "replay"],
                                   cwd=root, text=True).split() if sys.platform == "darwin" else []
    files = [ROOT / "graphics/nvn/tests/t_bind_stage_fast.c", "graphics/nvn/tests/nvn_clear_view_unused.c",
             *(REPLAY / (n + ".c") for n in MODULES),
             "graphics/nvn/gfx/nvn/nvn_tex.c", "graphics/nvn/gfx/tex/nvn_deswizzle.c"]
    with tempfile.TemporaryDirectory(prefix="s2a-bind-stage-") as d:
        tmp = Path(d)
        objects = []
        for i, src in enumerate(files):
            obj = tmp / f"unit{i}.o"
            subprocess.run([*cc, *flags, "-c", src, "-o", obj], cwd=root, check=True)
            objects.append(obj)

        def build(src):
            c, obj, exe = tmp / "rp_draw.c", tmp / "draw.o", tmp / "test"
            src = replace(src, BUILD_ENTRY, "    test_bind_builds++;\n" + BUILD_ENTRY)
            c.write_text("unsigned test_bind_builds;\n" + src + HOOKS)
            subprocess.run([*cc, *flags, "-c", c, "-o", obj], cwd=root, check=True)
            subprocess.run([*cc, *san, *(["-pie"] if pie else []), *objects, obj, *weak, "-pthread", "-lm", "-o", exe],
                           cwd=root, check=True)
            return exe

        def run(exe, mode):
            argv = [exe]
            if mode == "empty":
                argv.append("--empty")
            env = {**os.environ, "T_BIND_PART": mode if mode != "empty" else "0"}
            return subprocess.run(argv, cwd=root, env=env, capture_output=True, text=True, timeout=45)

        exe = build(source)
        for mode in ("empty", "0", "1", "2"):
            result = run(exe, mode)
            if result.returncode:
                raise SystemExit(result.stdout + result.stderr)
            print(f"{mode}: {result.stdout}", end="", flush=True)
        if args.sanitize or args.no_mutations:
            return
        print("【负对照开始】", flush=True)
        for name, old, new, mode, want in [
            ("整组快退失效", 'if (keep && !patch_ubo && flag_read("nvk_bind_fast"))',
             'if (0 && keep && !patch_ubo && flag_read("nvk_bind_fast"))', "0", "keep_skipped_build"),
            ("空阶段快退失效", "if (gfx && pg->nent[pi] == 0 && g_lb[pi].ok",
             "if (0 && gfx && pg->nent[pi] == 0 && g_lb[pi].ok", "empty", "empty_skipped_build"),
            ("跳过前漏计已沿用项", "__atomic_fetch_add(&g_bp[chk ? 2 : 1], 1, __ATOMIC_RELAXED)",
             "__atomic_fetch_add(&g_bp[chk ? 2 : 1], 0, __ATOMIC_RELAXED)",
             "2", "partial_skip_flushed"),
            ("图形键误读计算尾", "    if (k->has_ub) {", "    if (1) {", "0", "gfx_prefix_matches"),
            ("计算键漏掉计算尾", "    if (k->has_ub) {", "    if (0) {", "0", "dims_miss"),
            ("DRV2 图像被组合槽覆盖", "if (r >= 32 && (!k.h[r] || (r - 32 < 8 && k.img[r - 32]))) continue;",
             "if (r >= 32 && !k.h[r]) continue;", "0", "drv2_image_overlap"),
        ]:
            mutant = replace(source, old, new)
            if want == "dims_miss":
                mutant = replace(mutant, "return k->has_ub ? sizeof *k : offsetof(drv0_key, dim);",
                                 "(void)k; return offsetof(drv0_key, dim);")
            result = run(build(mutant), mode)
            reds = [line for line in result.stdout.splitlines() if "【红】" in line]
            if result.returncode != 1 or not any(want in line for line in reds):
                raise SystemExit(f"{name} 未命中 {want}\n{result.stdout}{result.stderr}")
            print(f"{name} → {want}", flush=True)
        print("【负对照结束】")


if __name__ == "__main__":
    main()
