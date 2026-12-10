#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
"""实际回放宿主夹具，给池镜像表的慢查计数，源码插桩只发生在临时副本。"""
import argparse
import os
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[3]
REPLAY = Path("graphics/nvn/replay")
MODULES = ("rp_exec rp_copy_t2b rp_clear_tex rp_draw_tex rp_state rp_entry rp_res rp_draw "
           "rp_pass rp_present rp_split nvn_unimpl").split()


def replace(source, old, new):
    if source.count(old) != 1:
        raise SystemExit(f"插桩或变异锚点不唯一：{old}")
    return source.replace(old, new)


def instrument(source, baseline):
    anchor = "static nvn_hmap g_shadow = {.klen = 8};"
    idx = source.index("\n", source.index(anchor))
    source = source[:idx] + """
static uint64_t g_test_shadow_map_reads;
static void *test_shadow_hm_get(const nvn_hmap *map, const void *key) {
    if (map == &g_shadow) g_test_shadow_map_reads++;
    return nvn_hm_get(map, key);
}
#define nvn_hm_get test_shadow_hm_get
uint64_t rp_test_shadow_map_reads(void) {
    pthread_mutex_lock(&g_bmu);
    const uint64_t result = g_test_shadow_map_reads;
    pthread_mutex_unlock(&g_bmu);
    return result;
}
""" + source[idx:]
    if not baseline:
        source += """
int rp_test_shadow_ic_at(unsigned slot, const void *mem) {
    pthread_mutex_lock(&g_bmu);
    const int result = g_shadow_ic[slot].mem == mem && g_shadow_ic[slot].s != NULL;
    pthread_mutex_unlock(&g_bmu);
    return result;
}
unsigned rp_test_shadow_ic_used(void) {
    pthread_mutex_lock(&g_bmu);
    unsigned count = 0;
    for (unsigned i = 0; i < 64; i++) count += g_shadow_ic[i].s != NULL;
    pthread_mutex_unlock(&g_bmu);
    return count;
}
int rp_test_shadow_lookup_state(const uint8_t *mem) {
    pthread_mutex_lock(&g_bmu);
    const struct shadow *s = shadow_lookup_locked(mem);
    const int result = s ? (s->failed ? -1 : 1) : 0;
    pthread_mutex_unlock(&g_bmu);
    return result;
}
"""
    return source


def run(root, buf, args):
    cc = os.environ.get("CC", "cc")
    flags = ["-std=c11", "-O1", "-g", "-D_DEFAULT_SOURCE", "-DS2A_TEST_SHADOW_IC",
             "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter",
             "-I.", "-Igraphics/nvn/gfx/nvn", "-Igraphics/nvn/gfx/nvn/include",
             "-Igraphics/nvn/gfx/tex", "-Igraphics/nvn/tests", f"-I{REPLAY}"]
    if args.baseline:
        flags += ["-DS2A_TEST_SHADOW_BASELINE"]
    san = [f"-fsanitize={args.sanitize}", "-fno-sanitize-recover=all"] if args.sanitize else []
    flags += san
    weak = subprocess.check_output([sys.executable, "tools/weak_link_decl.py", "flags", "replay"],
                                   cwd=root, text=True).split() if sys.platform == "darwin" else []
    files = [args.test_source or ROOT / "graphics/nvn/tests/t_nvn_replay.c", "graphics/nvn/tests/nvn_clear_view_unused.c",
             *(REPLAY / (n + ".c") for n in MODULES), "graphics/nvn/gfx/nvn/nvn_tex.c", "graphics/nvn/gfx/tex/nvn_deswizzle.c"]
    with tempfile.TemporaryDirectory(prefix="s2a-shadow-") as d:
        tmp = Path(d)
        objects = []
        for i, src in enumerate(files):
            obj = tmp / f"common{i}.o"
            subprocess.run([cc, *flags, "-c", src, "-o", obj], cwd=root, check=True)
            objects.append(obj)

        def build_run(source, option):
            src, obj, exe = tmp / "rp_buf.c", tmp / "buf.o", tmp / "test"
            src.write_text(instrument(source, args.baseline))
            subprocess.run([cc, *flags, "-c", src, "-o", obj], cwd=root, check=True)
            subprocess.run([cc, *san, *objects, obj, *weak, "-lm", "-o", exe], cwd=root, check=True)
            return subprocess.run([exe, option], cwd=root, capture_output=True, text=True, timeout=75)

        result = build_run(buf, "--shadow-baseline" if args.baseline else "--shadow-ic")
        if result.returncode:
            raise SystemExit(result.stdout + result.stderr)
        print(result.stdout, end="", flush=True)
        if args.baseline or args.sanitize or args.no_mutations:
            return
        cases = [
            ("删池漏清", "if (e->mem == mem) *e = (struct shadow_ic_entry){0};",
             "(void)e;", "  dropped"),
            ("重置漏清", "    memset(g_shadow_ic, 0, sizeof g_shadow_ic);",
             "    (void)0;", "  reset"),
            ("缓存失败条目", "if (s && !s->failed) *shadow_ic_slot(mem) =",
             "if (s) *shadow_ic_slot(mem) =", "  failed_uncached"),
            ("槽下标错位", "    return &g_shadow_ic[((uintptr_t)mem * 0x9E3779B97F4A7C15ull) >> 58];",
             "    return &g_shadow_ic[(((uintptr_t)mem * 0x9E3779B97F4A7C15ull) >> 58) ^ 1];",
             "rp_test_shadow_ic_at(slot, a)"),
        ]
        print("【负对照开始】", flush=True)
        for name, old, new, expected in cases:
            mutant = build_run(replace(buf, old, new), "--shadow-ic")
            output = mutant.stdout + mutant.stderr
            if mutant.returncode != 1 or expected not in output:
                raise SystemExit(f"{name} 未命中「{expected}」\n{output}")
            print(f"{name} → {expected.strip()}", flush=True)
        print("【负对照结束】")



def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--tree", type=Path, default=ROOT)
    parser.add_argument("--buf", type=Path)
    parser.add_argument("--test-source", type=Path)
    parser.add_argument("--baseline", action="store_true")
    parser.add_argument("--sanitize", choices=["address,undefined", "thread"])
    parser.add_argument("--no-mutations", action="store_true")
    args = parser.parse_args()
    buf = (args.buf or args.tree / REPLAY / "rp_buf.c").read_text()
    run(args.tree, buf, args)


if __name__ == "__main__":
    main()
