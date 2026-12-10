#!/usr/bin/env python3
"""Run the dirty-log timing fixture with the real buffer resolver."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

from rp_rec_mutation_test import CORE, FLAGS, REPO, WEAK

BUF = "graphics/nvn/replay/rp_buf.c"
TESTS = "graphics/nvn/tests/"
CHUNK_TIMER = "const uint64_t w0 = res_tm_on() ? res_now() : 0;"
MUTANTS = (
    (CHUNK_TIMER, "const uint64_t w0 = atomic_load(&g_res_tm) ? res_now() : 0;", None, "disabled-timing"),
    (CHUNK_TIMER, "const uint64_t w0 = 0;", "concurrent", "enabled-timing"),
    ("if (k & 255) return enabled;", "(void)k; return enabled;", None, "refresh-on"),
)


def replace_once(source, anchor, replacement):
    if source.count(anchor) != 1:
        raise SystemExit(f"锚点缺失或重复 {anchor}")
    return source.replace(anchor, replacement)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--baseline")
    parser.add_argument("--sanitizer", choices=("address", "thread"))
    args = parser.parse_args()
    extra = ["-fsanitize=" + args.sanitizer, "-fno-omit-frame-pointer"] if args.sanitizer else []
    cc = [os.environ.get("CC", "cc"), *FLAGS, *extra, "-Werror", "-DT_BUF_RES_CLOCK_PROBE"]
    code = (subprocess.check_output(["git", "show", f"{args.baseline}:{BUF}"], cwd=REPO, text=True)
            if args.baseline else (REPO / BUF).read_text())

    with tempfile.TemporaryDirectory(prefix="buf_res_tm_") as temp:
        work = Path(temp)
        sources = [TESTS + "t_buf_res_tm.c", TESTS + "nvn_clear_view_unused.c", *(s for s in CORE if s != BUF)]
        objs = []
        for source in sources:
            obj = work / (Path(source).stem + ".o")
            subprocess.run([*cc, "-c", source, "-o", obj], check=True, cwd=REPO)
            objs.append(obj)

        def build(source):
            copy = work / "rp_buf.c"
            exe = work / "t_buf_res_tm"
            anchor = "static uint64_t res_now(void) {"
            source = replace_once(source, anchor, "extern void test_buf_res_clock(void);\n" +
                                  anchor + " test_buf_res_clock();")
            copy.write_text(source)
            subprocess.run([*cc, copy, *objs, *WEAK, "-pthread", "-lm", "-o", exe], check=True, cwd=REPO)
            return exe

        def run(exe, mode=None, red=None):
            proc = subprocess.run([exe, *([mode] if mode else [])], text=True, capture_output=True,
                                  cwd=REPO, timeout=60)
            print(proc.stdout + proc.stderr, end="", flush=True)
            if red:
                if proc.returncode != 1 or f"RED {red}" not in proc.stdout.splitlines():
                    raise SystemExit(f"未命中负对照 {red}")
            elif proc.returncode or "✓ t_buf_res_tm" not in proc.stdout:
                raise SystemExit("正例失败")

        if args.baseline:
            run(build(code), red="disabled-timing")
            return
        exe = build(code)
        run(exe)
        run(exe, "concurrent")
        if not args.sanitizer:
            print("【负对照开始】", flush=True)
            for anchor, replacement, mode, red in MUTANTS:
                run(build(replace_once(code, anchor, replacement)), mode, red)
            print("【负对照结束】", flush=True)
            print("✓ t_buf_res_tm：3 个变异命中指定断言", flush=True)


if __name__ == "__main__":
    main()
