#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors

"""Compile the production HLE address table in isolation, without a graphics backend."""

import argparse
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

TEST = Path(__file__).with_name("t_nvn_ga2ca_memo.c").resolve()
HLE = TEST.parent.parent / "gfx/nvn/hle_nvn.c"
START = "#define GVA_LO "
END = "// 驱动给出 GPU 地址的地方"


def build_and_run(out, text, *, case=None, sanitizer=None):
    (out / "gva_under_test.inc").write_text(text, encoding="utf-8")
    exe = out / "t_ga2ca_memo"
    cc = shlex.split(os.environ.get("CC", "cc"))
    flags = [f"-fsanitize={sanitizer}", "-fno-omit-frame-pointer"] if sanitizer else []
    subprocess.run([*cc, "-std=c11", "-D_DEFAULT_SOURCE", "-O2", "-g", "-Wall", "-Wextra",
                    "-Werror", "-pthread", *flags, "-I", str(out), str(TEST), "-o", str(exe)], check=True)
    env = dict(os.environ, ASAN_OPTIONS="halt_on_error=1", TSAN_OPTIONS="halt_on_error=1")
    return subprocess.run([str(exe), *([case] if case else [])], env=env, text=True,
                          stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=120)


# Remove exactly one safety check. Each variant must reach its own behavior assertion.
MUTATIONS = (
    ("stale-free", "reuse",
     "        gva_write_begin();\n        memmove(g_gva + i, g_gva + i + 1, (size_t)(g_ngva - i - 1) * sizeof *g_gva);\n        g_ngva--;\n        gva_write_end();",
     "        memmove(g_gva + i, g_gva + i + 1, (size_t)(g_ngva - i - 1) * sizeof *g_gva);\n        g_ngva--;",
     "free invalidates the retired interval"),
    ("stale-extend", "extend",
     "            gva_write_begin();\n            g_gva[i].n = n;\n            gva_write_end();",
     "            g_gva[i].n = n;", "extend invalidates old interval"),
    ("uncapped-tail", "extend",
     "        if (lo < g_ngva && entry.n >= g_gva[lo].g - entry.g) entry.n = g_gva[lo].g - entry.g - 1;\n",
     "", "next pool wins at shared endpoint"),
    ("stale-restore", "restore",
     "    gva_write_begin();\n    free(g_gva); g_gva = e; g_ngva = g_cgva = n;\n    gva_write_end();",
     "    free(g_gva); g_gva = e; g_ngva = g_cgva = n;", "restore discards old memo"),
)


def run_mutations(out, segment):
    print("【负对照开始】", flush=True)
    for name, case, before, after, diagnostic in MUTATIONS:
        if segment.count(before) != 1:
            raise SystemExit(f"{name}: mutation anchor must occur once")
        result = build_and_run(out, segment.replace(before, after), case=case)
        if result.returncode != 1 or f"FAIL ga2ca: {diagnostic} (" not in result.stdout:
            raise SystemExit(f"{name}: missed the expected assertion\n{result.stdout}")
        print(f"{name}: {result.stdout.strip()}")
    print("【负对照结束】")

def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--case", choices=("hot", "multi", "extend", "reuse", "restore", "writer-overlap", "concurrent"))
    parser.add_argument("--sanitizer", choices=("address", "thread"))
    parser.add_argument("--mutations", action="store_true")
    args = parser.parse_args()
    text = HLE.read_text(encoding="utf-8")
    start = text.index(START)
    segment = text[start:text.index(END, start)]
    with tempfile.TemporaryDirectory(prefix="ga2ca-memo-") as directory:
        result = build_and_run(Path(directory), segment, case=args.case, sanitizer=args.sanitizer)
        print(result.stdout, end="")
        if not result.returncode and args.mutations:
            run_mutations(Path(directory), segment)
        return result.returncode


if __name__ == "__main__":
    raise SystemExit(main())
