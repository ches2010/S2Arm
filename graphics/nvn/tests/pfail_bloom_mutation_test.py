#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
"""回放正常绘制与前瞻入口的失败筛选夹具。插桩与变异都在源码副本。"""
import argparse
import os
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[3]
REPLAY = Path("graphics/nvn/replay")
MODULES = ("rp_exec rp_copy_t2b rp_clear_tex rp_draw_tex rp_state rp_entry rp_res rp_buf "
           "rp_pass rp_present rp_split nvn_unimpl").split()


def replace(source, old, new):
    if source.count(old) != 1:
        raise SystemExit(f"变异或插桩锚点不唯一：{old}")
    return source.replace(old, new)


def instrument(source, baseline):
    anchor = "static rp_pfail_k rp_pfail_key(const nvn_gpu_pipe_desc *d) {"
    source = replace(source, anchor, "static uint64_t g_test_pfail_hashes;\n" + anchor + "\n    g_test_pfail_hashes++;")
    source += "\nuint64_t rp_test_pfail_hash_count(void) { return g_test_pfail_hashes; }\n"
    if not baseline:
        source += """
uint64_t rp_test_pfail_mask(const nvn_gpu_pipe_desc *d) { return rp_pfail_sh_mask(d); }
uint64_t rp_test_pfail_bits(void) { return g_pfail_sh_bloom; }
size_t rp_test_pfail_retry_count(void) { return g_pipe_retry.n; }
void rp_test_pfail_record(const nvn_gpu_pipe_desc *d) {
    rp_pfail_note(rp_pfail_key(d), d, NVN_GPU_E_COMPILE, "test peek failure");
}
void rp_test_pfail_peek(const uint8_t *rec, const p_set_rt *rt) {
    struct pk_walk walk = {.S = rp_S, .dirty = RP_CHG_PIPE};
    rp_pass_peek_init(&walk.pass);
    rp_pass_peek_set_rt(&walk.pass, rt);
    op_hdr h;
    memcpy(&h, rec, sizeof h);
    pk_draw(&walk, rec, h);
}
"""
    return source


def run(root, draw, peek, args):
    cc = os.environ.get("CC", "cc")
    flags = ["-std=c11", "-O1", "-g", "-D_DEFAULT_SOURCE", "-DS2A_TEST_PFAIL_BLOOM", "-Wall", "-Wextra", "-Werror",
             "-Wno-unused-parameter", "-I.", "-Igraphics/nvn/gfx/nvn", "-Igraphics/nvn/gfx/nvn/include",
             "-Igraphics/nvn/gfx/tex", "-Igraphics/nvn/tests", f"-I{REPLAY}"]
    if args.baseline:
        flags += ["-DS2A_TEST_PFAIL_BASELINE"]
    sanitizer = ["-fsanitize=address,undefined", "-fno-sanitize-recover=all"] if args.sanitize else []
    flags += sanitizer
    weak = subprocess.check_output([sys.executable, "tools/weak_link_decl.py", "flags", "replay"],
                                   cwd=root, text=True).split() if sys.platform == "darwin" else []
    files = [args.test_source or ROOT / "graphics/nvn/tests/t_nvn_replay.c", "graphics/nvn/tests/nvn_clear_view_unused.c",
             *(REPLAY / (n + ".c") for n in MODULES), "graphics/nvn/gfx/nvn/nvn_tex.c", "graphics/nvn/gfx/tex/nvn_deswizzle.c"]
    with tempfile.TemporaryDirectory(prefix="s2a-pfail-") as d:
        tmp = Path(d)
        base_objects = []
        for i, src in enumerate(files):
            obj = tmp / f"base{i}.o"
            subprocess.run([cc, *flags, "-c", src, "-o", obj], cwd=root, check=True)
            base_objects.append(obj)

        def build_run(source, peek_source, option):
            (tmp / "rp_draw.c").write_text(instrument(source, args.baseline))
            (tmp / "rp_peek.inc").write_text(peek_source)
            obj, exe = tmp / "draw.o", tmp / "test"
            subprocess.run([cc, *flags, "-c", tmp / "rp_draw.c", "-o", obj], cwd=root, check=True)
            subprocess.run([cc, *sanitizer, *base_objects, obj, *weak, "-lm", "-o", exe], cwd=root, check=True)
            return subprocess.run([exe, option], cwd=root, capture_output=True, text=True, timeout=75)

        result = build_run(draw, peek, "--pfail-baseline" if args.baseline else "--pfail-bloom")
        if result.returncode:
            raise SystemExit(result.stdout + result.stderr)
        print(result.stdout, end="", flush=True)
        if args.baseline or args.sanitize or args.no_mutations:
            return
        cases = [
            ("漏登记 Bloom 位", "draw", "    g_pfail_sh_bloom |= rp_pfail_sh_mask(d);",
             "    /* mutant: omit Bloom bits */", 'nvn_unimpl_count("gpu", "pipe_get_cached_fail") == 5'),
            ("漏清 Bloom", "draw", "    g_pfail_sh_bloom = 0;", "    (void)0;", "rp_test_pfail_bits() == 0"),
            ("漏掉 TCS 句柄", "draw", "rp_pfail_sh_rot((uintptr_t)d->st[3].sh, 39)", "0", "changed"),
            ("跳过重试清理", "draw", "if (pf_have) rp_pfail_ok(&pfk);",
             "if (0 && pf_have) rp_pfail_ok(&pfk);", "rp_test_pfail_retry_count() == 0"),
            ("前瞻误推已失败管线", "peek", "    if (rp_pfail_may_hit(&pd)) {", "    if (0) {",
             "g_pfail_peek_kicks == 1 && rp_test_pfail_hash_count()"),
        ]
        print("【负对照开始】", flush=True)
        for name, target, before, after, expected in cases:
            sources = {"draw": draw, "peek": peek}
            sources[target] = replace(sources[target], before, after)
            mutant = build_run(sources["draw"], sources["peek"], "--pfail-bloom")
            output = mutant.stdout + mutant.stderr
            if mutant.returncode != 1 or expected not in output:
                raise SystemExit(f"{name} 未命中「{expected}」\n{output}")
            print(f"{name} → {expected}", flush=True)
        print("【负对照结束】")



def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--tree", type=Path, default=ROOT)
    parser.add_argument("--draw", type=Path)
    parser.add_argument("--peek", type=Path)
    parser.add_argument("--test-source", type=Path)
    parser.add_argument("--baseline", action="store_true")
    parser.add_argument("--sanitize", action="store_true")
    parser.add_argument("--no-mutations", action="store_true")
    args = parser.parse_args()
    draw = (args.draw or args.tree / REPLAY / "rp_draw.c").read_text()
    peek = (args.peek or args.tree / REPLAY / "rp_peek.inc").read_text()
    run(args.tree, draw, peek, args)


if __name__ == "__main__":
    main()
