#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""用真实回放入口验安全点与帧账。计数及变异只写临时源码副本。"""
import argparse
import os
from pathlib import Path
import re
import shlex
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[3]
REPLAY = Path("graphics/nvn/replay")
MODULES = ("rp_copy_t2b rp_clear_tex rp_draw_tex rp_state rp_entry rp_res rp_buf "
           "rp_draw rp_pass rp_present rp_split nvn_unimpl").split()
EPOCH_CHECK = "if (__builtin_expect(atomic_load_explicit(sp_ep, memory_order_relaxed) != 0, 0))"
DRAW_FLUSH = "if (draws) __atomic_fetch_add(&g_fr_draws, draws, __ATOMIC_RELAXED);"


def replace(source, old, new):
    if source.count(old) != 1:
        raise SystemExit(f"测试锚点不唯一：{old}")
    return source.replace(old, new)


def instrument(source):
    source = replace(source, "static uint64_t exec_list(",
                     "extern unsigned test_exec_draw_adds;\n"
                     "int test_exec_state_op(uint32_t, const void *, uint32_t);\n"
                     "static uint64_t exec_list(")
    source = replace(source, "if (!rp_state_op(h.op, a, h.size))",
                     "if (!test_exec_state_op(h.op, a, h.size))")
    source, count = re.subn(r"__atomic_fetch_add\(&g_fr_draws, (draws|1), __ATOMIC_RELAXED\)",
                          r"(test_exec_draw_adds++, __atomic_fetch_add(&g_fr_draws, \1, __ATOMIC_RELAXED))", source)
    if count > 1:
        raise SystemExit("帧账原子加的位置不唯一")
    return source


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--tree", type=Path, default=ROOT)
    parser.add_argument("--source", type=Path)
    parser.add_argument("--baseline", choices=["per-draw", "per-list"])
    parser.add_argument("--sanitize", choices=["address,undefined", "thread"])
    parser.add_argument("--no-mutations", action="store_true")
    args = parser.parse_args()
    root = args.tree.resolve()
    source = (args.source or root / REPLAY / "rp_exec.c").read_text()
    cc = shlex.split(os.environ.get("CC", "cc"))
    san = [f"-fsanitize={args.sanitize}", "-fno-sanitize-recover=all"] if args.sanitize else []
    flags = ["-std=c11", "-O1", "-g", "-D_DEFAULT_SOURCE", "-Wall", "-Wextra", "-Werror",
             "-I.", "-Igraphics/nvn/gfx/nvn", "-Igraphics/nvn/gfx/nvn/include",
             "-Igraphics/nvn/gfx/tex", "-Igraphics/nvn/tests", f"-I{REPLAY}", *san]
    weak = subprocess.check_output(
        [sys.executable, "tools/weak_link_decl.py", "flags", "replay"],
        cwd=root, text=True).split() if sys.platform == "darwin" else []
    files = [ROOT / "graphics/nvn/tests/t_exec_list_fastpath.c",
             "graphics/nvn/tests/nvn_clear_view_unused.c",
             *(REPLAY / (n + ".c") for n in MODULES),
             "graphics/nvn/gfx/nvn/nvn_tex.c", "graphics/nvn/gfx/tex/nvn_deswizzle.c"]
    with tempfile.TemporaryDirectory(prefix="s2a-exec-list-") as d:
        tmp = Path(d)
        objects = []
        for i, src in enumerate(files):
            obj = tmp / f"unit{i}.o"
            subprocess.run([*cc, *flags, "-c", src, "-o", obj], cwd=root, check=True)
            objects.append(obj)

        def run(src, option=()):
            c, obj, exe = tmp / "rp_exec.c", tmp / "exec.o", tmp / "fixture"
            c.write_text(instrument(src))
            subprocess.run([*cc, *flags, "-c", c, "-o", obj], cwd=root, check=True)
            subprocess.run([*cc, *san, *objects, obj, *weak, "-pthread", "-lm", "-o", exe],
                           cwd=root, check=True)
            return subprocess.run([exe, *option], cwd=root, capture_output=True, text=True, timeout=30)

        result = run(source, [f"--baseline-{args.baseline}"] if args.baseline else [])
        if result.returncode:
            raise SystemExit(result.stdout + result.stderr)
        print(result.stdout, end="", flush=True)
        if args.baseline or args.sanitize or args.no_mutations:
            return
        print("【负对照开始】", flush=True)
        for name, old, new, expected in [
            ("漏检查活动 epoch", EPOCH_CHECK, "if (sp_ep == &replay_poll_each_record)", "parked_before_second && quiesces == 1"),
            ("漏记整条列表", DRAW_FLUSH, "(void)draws;", "test_exec_draw_adds == expected_adds && delta == 500"),
            ("坏记录退出漏记", "            break;   // 按这条列表的 END 处理：走下面唯一的出口",
             "            draws = 0; break;", "rp_present_draw_count() - before == 3"),
        ]:
            mutant = run(replace(source, old, new))
            red = [line for line in mutant.stdout.splitlines() if line.startswith("【红】")]
            if mutant.returncode != 1 or not any(expected in line for line in red):
                raise SystemExit(f"{name} 未命中目标断言\n{mutant.stdout}{mutant.stderr}")
            print(f"{name} → {expected}", flush=True)
        print("【负对照结束】")


if __name__ == "__main__":
    main()
